#include "PcodeToLLVMInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

namespace notdec::bin2llvm {

PcodeLowerer::PcodeLowerer(llvm::LLVMContext &context, llvm::Module &module,
               llvm::Function &function, llvm::IRBuilder<> &builder,
               const PcodeLoweringConfig &config)
      : Context(context), Module(module), Function(function), Builder(builder),
        Config(config) {
  }

bool PcodeLowerer::lower(const PcodeProgram &program, std::string &errorMessage) {
    std::vector<RegisterInfo> windowRegisters =
        x87WindowRegisters(program.Registers);
    Registers = std::make_unique<RegisterStorage>(Context, Module,
                                                  windowRegisters,
                                                  program.IsBigEndian);
    StVarnodes[0] = x87StackVarnode(windowRegisters, 0);
    StVarnodes[1] = x87StackVarnode(windowRegisters, 1);

    if (program.Ops.empty() && !usesNativeCfg()) {
      return true;
    }

    CurrentProgramOps = &program.Ops;
    CurrentProgram = &program;
    prepareX86CallReturnStackSuppression(program);
    prepareX86PcThunkSuppression(program);
    prepareSseFloatWriteMarkers(program);
    prepareX87Window(program);
    if (!buildBasicBlocks(program, errorMessage)) {
      return false;
    }
    prepareMaterializedUniques(program);
    llvm::BasicBlock *entryBlock = entryBlockForProgram(errorMessage);
    if (entryBlock == nullptr) {
      return false;
    }
    // x87 入口深度 0（x86-64 SysV：long double 参数走栈传递，见
    // NativeRegisterElimination 的 isX87StackRegisterName）。整函数深度都能静态
    // 证明时启用精确窗口模型；证不出来就退回旧模型（入口空槽读已由 poison
    // 规则兜住，不会再产生 unknown）。
    if (pointerByteSize() == 8) {
      PreciseX87Depth = computeX87BlockDepths(program, *entryBlock);
    }
    Builder.CreateBr(entryBlock);

    for (size_t blockIndex = 0; blockIndex < BlockStarts.size(); ++blockIndex) {
      size_t start = BlockStarts[blockIndex];
      size_t end = BlockEnds[blockIndex];
      Builder.SetInsertPoint(BlockForStart[start]);
      CurrentNativeBlockAddress = blockAddressForIndex(blockIndex);
      X87Depth.reset();
      if (PreciseX87Depth) {
        auto depthIt = X87BlockEntryDepth.find(start);
        if (depthIt != X87BlockEntryDepth.end()) {
          X87Depth = depthIt->second;
        }
      }
      // Native mode may split one machine block into several LLVM blocks for
      // instruction-internal p-code control flow, e.g. CMOV. These internal
      // blocks still belong to the same native block, so unique temporaries
      // computed before the split must remain visible.
      if (!isInternalPcodeBlock(blockIndex)) {
        clearCachedValues();
        PicBaseByVarnode.clear();
      }
      llvm::BasicBlock *nativeFallback = usesNativeCfg() ? nullptr
                                                         : nextBlock(blockIndex);

      bool ended = false;
      for (size_t opIndex = start; opIndex < end; ++opIndex) {
        CurrentOpIsFloatWrite = FloatWriteOpIndices.count(opIndex) != 0;
        CurrentOp = &program.Ops[opIndex];
        auto x87It = X87Groups.find(opIndex);
        if (x87It != X87Groups.end()) {
          if (!lowerX87Window(x87It->second, errorMessage)) {
            CurrentOp = nullptr;
            return false;
          }
          CurrentOp = nullptr;
          opIndex = x87It->second.End - 1;
          continue;
        }
        if (SuppressedPcodeOpIndices.count(opIndex) != 0) {
          auto baseIt = ThunkBaseWrites.find(opIndex);
          if (baseIt != ThunkBaseWrites.end()) {
            llvm::Value *value = llvm::ConstantInt::get(
                intType(baseIt->second.first.Size), baseIt->second.second);
            write(baseIt->second.first, value);
            PicBaseByVarnode[varnodeKey(baseIt->second.first)] =
                baseIt->second.second;
          }
          CurrentOp = nullptr;
          continue;
        }

        const PcodeOpView &op = program.Ops[opIndex];
        if (isTerminator(op.Opcode)) {
          if (!lowerTerminator(blockIndex, opIndex, op, nativeFallback,
                               errorMessage)) {
            CurrentOp = nullptr;
            return false;
          }
          CurrentOp = nullptr;
          ended = true;
          break;
        }

        if (!lowerOp(op, errorMessage)) {
          CurrentOp = nullptr;
          return false;
        }
        CurrentOp = nullptr;
        // 个别 op 会直接终止控制流（例如 ud2 的 invalidInstructionException
        // 归一到 llvm.trap + unreachable）。后续 p-code 已经不可达，不能继续
        // 往同一个块里插指令。
        if (Builder.GetInsertBlock()->getTerminator() != nullptr) {
          ended = true;
          break;
        }
      }

      if (!ended) {
        llvm::BasicBlock *next = nullptr;
        if (!nativeFallthroughBlock(blockIndex, next, errorMessage)) {
          return false;
        }
        if (next != nullptr) {
          Builder.CreateBr(next);
        } else {
          Builder.CreateRetVoid();
        }
      }
    }

    for (uint64_t blockAddress : EmptyNativeBlockAddresses) {
      auto blockIt = BlockForAddress.find(blockAddress);
      if (blockIt == BlockForAddress.end()) {
        errorMessage = "empty native block is missing an LLVM block";
        return false;
      }
      Builder.SetInsertPoint(blockIt->second);

      llvm::BasicBlock *successor = nullptr;
      if (!nativeEmptyBlockSuccessor(blockAddress, successor, errorMessage)) {
        return false;
      }
      if (successor != nullptr) {
        Builder.CreateBr(successor);
      } else {
        Builder.CreateRetVoid();
      }
    }

    for (llvm::BasicBlock *target : ExternalTargetBlocks) {
      Builder.SetInsertPoint(target);
      Builder.CreateRetVoid();
    }

    // 主 lowering 已经结束：块内缓存不再有"当前块"的意义，而且后处理会在任意
    // 指令位置插入新的读，前向值可能不支配插入点，必须先把表清掉。
    RegisterReadCache.clear();
    if (Registers != nullptr) {
      Registers->clearCachedRanges();
    }
    narrowMaskedRegisterReads();
    expandZeroExtensionRegisterWrites();
    llvm::EliminateUnreachableBlocks(Function);
    // 指令内循环物化的 unique alloca 在此提成 phi（mem2reg）：回边写入的
    // 值经循环头 phi 正确回流，而不是线性 lowering 时烤死的初始常量。
    if (!MaterializedUniqueSlots.empty()) {
      llvm::SmallVector<llvm::AllocaInst *, 4> allocas;
      for (const MaterializedUniqueSlot &slot : MaterializedUniqueSlots) {
        if (slot.Alloca != nullptr && llvm::isAllocaPromotable(slot.Alloca)) {
          allocas.push_back(slot.Alloca);
        }
      }
      if (!allocas.empty()) {
        llvm::DominatorTree domTree(Function);
        llvm::PromoteMemToReg(allocas, domTree);
      }
    }
    return true;
  }

namespace {

bool is64BitZeroExtendingGprUnitName(llvm::StringRef name) {
  static const char *const Names[] = {"RAX", "RBX", "RCX", "RDX", "RSI",
                                      "RDI", "RBP", "RSP", "R8",  "R9",
                                      "R10", "R11", "R12", "R13", "R14",
                                      "R15"};
  for (const char *candidate : Names) {
    if (name == candidate) {
      return true;
    }
  }
  // AArch64 x0..x30 are 64-bit GPRs; writes to the 32-bit wN view zero-extend
  // into xN just like x86-64 E* writes zero-extend into R*.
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

llvm::GlobalVariable *registerGlobalForPointer(llvm::Value *pointer) {
  if (pointer == nullptr) {
    return nullptr;
  }
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      pointer->stripPointerCasts());
  if (global == nullptr || global->getMetadata("notdec.register") == nullptr) {
    return nullptr;
  }
  return global;
}

} // namespace

// zext 的低位值是否已经由紧邻的前一条 [0:32) 部分写写进同一寄存器。lift 层
// 做完"写后读回"前向之后，`EAX = ...` 就是一条 partial_write，紧随其后的
// `RAX = zext(EAX)` 的操作数直接指向前者的写入值，低位不需要再写一次。
static bool lowBitsWrittenBefore(llvm::StoreInst *store,
                                 llvm::GlobalVariable *global,
                                 llvm::Value *low) {
  for (llvm::Instruction *it = store->getPrevNode(); it != nullptr;
       it = it->getPrevNode()) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(it);
    if (call != nullptr) {
      if (std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*call)) {
        if (write->Global != global) {
          continue;
        }
        if (write->BitOffset != 0 || write->WriteWidth != 32) {
          return false;
        }
        return call->getArgOperand(1) == low;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && callee->getName().starts_with("notdec.")) {
        // 其余 notdec helper（partial_read / x87 / 段基址）不改写整数 GPR。
        continue;
      }
      // 普通调用可能改写目标寄存器，保守放弃。
      return false;
    }
    if (auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(it)) {
      if (registerGlobalForPointer(otherStore->getPointerOperand()) == global) {
        return false;
      }
    }
  }
  return false;
}

void PcodeLowerer::expandZeroExtensionRegisterWrites() {
    llvm::SmallVector<llvm::StoreInst *, 32> candidates;
    for (llvm::BasicBlock &block : Function) {
      for (llvm::Instruction &inst : block) {
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr) {
          continue;
        }
        llvm::GlobalVariable *global =
            registerGlobalForPointer(store->getPointerOperand());
        if (global == nullptr ||
            !is64BitZeroExtendingGprUnitName(global->getName())) {
          continue;
        }
        auto *globalType =
            llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
        if (globalType == nullptr || globalType->getBitWidth() != 64) {
          continue;
        }
        auto *extend = llvm::dyn_cast<llvm::ZExtInst>(store->getValueOperand());
        if (extend == nullptr) {
          continue;
        }
        auto *sourceType =
            llvm::dyn_cast<llvm::IntegerType>(extend->getSrcTy());
        if (sourceType == nullptr || sourceType->getBitWidth() != 32) {
          continue;
        }
        candidates.push_back(store);
      }
    }
    if (candidates.empty()) {
      return;
    }

    llvm::Type *writeType = llvm::Type::getInt32Ty(Context);
    llvm::Type *offsetType = llvm::Type::getInt64Ty(Context);
    auto emitPartialWrite = [&](llvm::IRBuilder<> &builder,
                                llvm::GlobalVariable *global,
                                llvm::Value *value, uint64_t bitOffset,
                                llvm::MDNode *accessMetadata,
                                llvm::MDNode *floatMetadata) {
      llvm::Function *callee = getOrInsertNativeRegisterPartialWrite(
          Module, global->getType(), writeType, /*fullWidth=*/64,
          /*writeWidth=*/32);
      llvm::CallInst *call = builder.CreateCall(
          callee, {global, value, llvm::ConstantInt::get(offsetType, bitOffset)});
      if (accessMetadata != nullptr) {
        call->setMetadata("notdec.register.access", accessMetadata);
      }
      if (floatMetadata != nullptr) {
        call->setMetadata("notdec.register.float_write", floatMetadata);
      }
      return call;
    };

    for (llvm::StoreInst *store : candidates) {
      if (store->getParent() == nullptr) {
        continue;
      }
      llvm::GlobalVariable *global =
          registerGlobalForPointer(store->getPointerOperand());
      auto *extend = llvm::cast<llvm::ZExtInst>(store->getValueOperand());
      llvm::Value *low = extend->getOperand(0);
      llvm::MDNode *accessMetadata = store->getMetadata("notdec.register.access");
      llvm::MDNode *floatMetadata = store->getMetadata("notdec.register.float_write");

      // "写 32 位子寄存器" 的标准形态：低位值就是同一寄存器 [0:32) 的读，而且
      // 读与写之间没有对同一寄存器的写。这时低位写等于把刚读到的值写回去，
      // 可以省掉，只留清零那条。
      bool lowAlreadyInPlace = false;
      auto *readCall = llvm::dyn_cast_or_null<llvm::CallInst>(low);
      if (readCall != nullptr && readCall->hasOneUse() &&
          readCall->getParent() == store->getParent()) {
        std::optional<NativeRegisterPartialReadInfo> read =
            parseNativeRegisterPartialRead(*readCall);
        if (read && read->Global == global && read->BitOffset == 0 &&
            read->ReadWidth == 32) {
          lowAlreadyInPlace = true;
          bool sawStore = false;
          for (llvm::Instruction *it = readCall->getNextNode(); it != nullptr;
               it = it->getNextNode()) {
            if (it == store) {
              sawStore = true;
              break;
            }
            if (auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(it)) {
              if (registerGlobalForPointer(otherStore->getPointerOperand()) ==
                  global) {
                lowAlreadyInPlace = false;
                break;
              }
              continue;
            }
            auto *otherCall = llvm::dyn_cast<llvm::CallBase>(it);
            if (otherCall == nullptr) {
              continue;
            }
            std::optional<NativeRegisterPartialWriteInfo> otherWrite =
                parseNativeRegisterPartialWrite(*otherCall);
            if (otherWrite && otherWrite->Global == global) {
              lowAlreadyInPlace = false;
              break;
            }
          }
          if (!sawStore) {
            lowAlreadyInPlace = false;
          }
        }
      }
      // lift 层现在会把"读刚写过的位段"直接前向（RegisterStorage 的按位区间
      // 值表），所以 zext 的操作数常常不再是 partial_read，而是紧邻的前一条
      // [0:32) partial_write 的写入值。这种情况下低位同样已经在寄存器里。
      if (!lowAlreadyInPlace) {
        lowAlreadyInPlace = lowBitsWrittenBefore(store, global, low);
      }

      llvm::IRBuilder<> builder(store);
      if (!lowAlreadyInPlace) {
        emitPartialWrite(builder, global, low, /*bitOffset=*/0, accessMetadata,
                         floatMetadata);
      }
      emitPartialWrite(builder, global, llvm::ConstantInt::get(writeType, 0),
                       /*bitOffset=*/32, accessMetadata, /*floatMetadata=*/nullptr);
      ++ZeroExtensionWritesExpanded;

      store->eraseFromParent();
      if (extend->use_empty()) {
        extend->eraseFromParent();
      }
      if (lowAlreadyInPlace && readCall != nullptr && readCall->use_empty()) {
        readCall->eraseFromParent();
      }
    }
  }

void PcodeLowerer::narrowMaskedRegisterReads() {
    // 这里给每条已有读在"原位置"补一条收窄读：插入点可能在任何块、任何指令
    // 之前，且不经过 PcodeLowerer 的换块检查，前向表会跨块命中 → 不支配的 use。
    // 直接关掉前向（读仍然按原来的方式发）。
    Registers->setRangeCacheEnabled(false);
    // 掩码用和宽用是两个独立的读：掩码那次读收窄成 partial_read，宽用那次
    // 保持整寄存器读（同一个整寄存器读既喂 and 掩码又喂宽的算术时，只收窄
    // 掩码这一路；全部使用者都是掩码时才把整读整个删掉）。
    for (const RegisterRead &entry : RegisterReads) {
      auto *readInst = llvm::dyn_cast<llvm::Instruction>(entry.Value);
      if (readInst == nullptr || readInst->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = entry.Value;
      auto *readType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
      if (readType == nullptr || value->use_empty()) {
        continue;
      }
      unsigned width = readType->getBitWidth();
      if (width <= 8) {
        continue; // 已经是一个字节，没什么可收窄
      }
      auto constantMaskFor = [&](llvm::User *user) -> llvm::ConstantInt * {
        auto *mask = llvm::dyn_cast<llvm::BinaryOperator>(user);
        if (mask == nullptr || mask->getOpcode() != llvm::Instruction::And) {
          return nullptr;
        }
        auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(mask->getOperand(0));
        auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(mask->getOperand(1));
        llvm::ConstantInt *constant = lhs != nullptr ? lhs : rhs;
        if (constant == nullptr || constant->getType() != readType) {
          return nullptr;
        }
        return constant;
      };
      llvm::APInt demanded = llvm::APInt::getZero(width);
      bool sawMask = false;
      bool sawWideUse = false;
      for (llvm::User *user : value->users()) {
        llvm::ConstantInt *constant = constantMaskFor(user);
        if (constant == nullptr) {
          sawWideUse = true;
          continue;
        }
        demanded |= constant->getValue();
        sawMask = true;
      }
      if (!sawMask) {
        continue; // 一个掩码用都没有，不用收窄
      }
      unsigned needed = demanded.getActiveBits();
      if (needed == 0 || needed >= width) {
        continue; // 掩码要全部位（或掩码为 0），收窄没有意义
      }
      unsigned narrowBits =
          needed <= 8 ? 8 : (needed <= 16 ? 16 : (needed <= 32 ? 32 : 64));
      uint32_t narrowSize = narrowBits / 8;
      if (narrowBits >= width || narrowSize >= entry.Access.Size) {
        continue;
      }
      // 先收集掩码使用者再改 operand：迭代 users() 期间改边会破坏遍历。
      std::vector<llvm::BinaryOperator *> maskUsers;
      for (llvm::User *user : value->users()) {
        if (constantMaskFor(user) != nullptr) {
          maskUsers.push_back(llvm::cast<llvm::BinaryOperator>(user));
        }
      }
      RegisterAccess access = entry.Access;
      access.Size = narrowSize;
      llvm::IRBuilder<> builder(readInst);
      llvm::Value *narrow = Registers->read(builder, access);
      if (narrow == nullptr ||
          narrow->getType() != llvm::IntegerType::get(Context, narrowBits)) {
        continue;
      }
      llvm::Value *extended = builder.CreateZExt(narrow, value->getType());
      for (llvm::BinaryOperator *mask : maskUsers) {
        mask->replaceUsesOfWith(value, extended);
      }
      ++MaskedRegisterReadsNarrowed;
      if (sawWideUse) {
        // 宽用还挂着这个整寄存器读：留着它，缓存也不动。
        continue;
      }
      // 缓存里指向旧读的条目换成新值，避免悬空（Values 与 UniqueRanges 同步）。
      replaceCachedValue(value, extended);
      readInst->eraseFromParent();
    }
    RegisterReads.clear();
  }

bool PcodeLowerer::usesNativeCfg() const {
    return !Config.BlockRanges.empty() || !Config.BlockSuccessors.empty();
  }

std::vector<std::pair<uint64_t, uint64_t>> PcodeLowerer::sortedNativeRanges() const {
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    ranges.reserve(Config.BlockRanges.size());
    for (const auto &[blockAddress, blockEnd] : Config.BlockRanges) {
      ranges.push_back({blockAddress, blockEnd});
    }
    std::sort(ranges.begin(), ranges.end(),
              [](const auto &lhs, const auto &rhs) {
                return lhs.first < rhs.first;
              });
    return ranges;
  }

bool PcodeLowerer::nativeRangesCoverAddress(uint64_t address) const {
    for (const auto &[blockAddress, blockEnd] : Config.BlockRanges) {
      if (address >= blockAddress && address < blockEnd) {
        return true;
      }
    }
    return false;
  }

std::optional<std::pair<uint64_t, uint64_t>>
  PcodeLowerer::nativeRangeForAddress(uint64_t address) const {
    for (const auto &[blockAddress, blockEnd] : Config.BlockRanges) {
      if (address >= blockAddress && address < blockEnd) {
        return std::make_pair(blockAddress, blockEnd);
      }
    }
    return std::nullopt;
  }

llvm::BasicBlock *PcodeLowerer::entryBlockForProgram(std::string &errorMessage) {
    if (!Config.EntryAddress) {
      return BlockForStart[BlockStarts.front()];
    }

    uint64_t entryAddress = *Config.EntryAddress;
    if (usesNativeCfg()) {
      for (const auto &[blockAddress, blockEnd] : sortedNativeRanges()) {
        if (entryAddress >= blockAddress && entryAddress < blockEnd) {
          auto blockIt = BlockForAddress.find(blockAddress);
          if (blockIt != BlockForAddress.end()) {
            return blockIt->second;
          }
          break;
        }
      }
    } else {
      auto blockIt = BlockForAddress.find(entryAddress);
      if (blockIt != BlockForAddress.end()) {
        return blockIt->second;
      }
    }

    std::ostringstream os;
    os << "entry address 0x" << std::hex << entryAddress
       << " is not covered by lowered p-code blocks";
    errorMessage = os.str();
    return nullptr;
  }

bool PcodeLowerer::isTerminator(PcodeOpcode opcode) {
    return opcode == PcodeOpcode::Branch ||
           opcode == PcodeOpcode::BranchInd ||
           opcode == PcodeOpcode::CBranch || opcode == PcodeOpcode::Return;
  }

bool PcodeLowerer::sameVarnode(const VarnodeView &lhs, const VarnodeView &rhs) {
    return lhs.Space == rhs.Space && lhs.Offset == rhs.Offset &&
           lhs.Size == rhs.Size;
  }

bool PcodeLowerer::isConstValue(const VarnodeView &varnode, uint64_t value,
                           uint32_t size) {
    return varnode.Space == "const" && varnode.Size == size &&
           varnode.Offset == value;
  }

bool PcodeLowerer::isRegisterNamed(const VarnodeView &varnode,
                              const char *registerName, uint32_t size) {
    return varnode.IsRegister && varnode.RegisterName &&
           *varnode.RegisterName == registerName && varnode.Size == size;
  }

std::optional<X86CallStackSpec>
  PcodeLowerer::x86CallStackSpec(const PcodeProgram &program) {
    if (program.IsBigEndian) {
      return std::nullopt;
    }

    bool hasRsp = false;
    bool hasRip = false;
    bool hasEsp = false;
    bool hasEip = false;
    for (const RegisterInfo &reg : program.Registers) {
      hasRsp |= reg.Name == "RSP" && reg.Size == 8;
      hasRip |= reg.Name == "RIP" && reg.Size == 8;
      hasEsp |= reg.Name == "ESP" && reg.Size == 4;
      hasEip |= reg.Name == "EIP" && reg.Size == 4;
    }
    if (hasRsp && hasRip) {
      return X86CallStackSpec{"x64", "RSP", 8};
    }
    if (hasEsp && hasEip) {
      return X86CallStackSpec{"i386", "ESP", 4};
    }
    return std::nullopt;
  }

bool PcodeLowerer::isX86StackPointer(const VarnodeView &varnode,
                                const X86CallStackSpec &spec) {
    return isRegisterNamed(varnode, spec.StackPointerRegister,
                           spec.PointerSize);
  }

bool PcodeLowerer::isX86StackPointerAdjust(const PcodeOpView &op,
                                      PcodeOpcode opcode,
                                      const X86CallStackSpec &spec) {
    return op.Opcode == opcode && op.Output &&
           isX86StackPointer(*op.Output, spec) && op.Inputs.size() == 2 &&
           isX86StackPointer(op.Inputs[0], spec) &&
           isConstValue(op.Inputs[1], spec.PointerSize, spec.PointerSize);
  }

bool PcodeLowerer::isX86ReturnAddressStore(const PcodeOpView &op,
                                      const VarnodeView &stackPointer,
                                      uint64_t fallthrough,
                                      const X86CallStackSpec &spec) {
    return op.Opcode == PcodeOpcode::Store && op.Inputs.size() == 3 &&
           sameVarnode(op.Inputs[1], stackPointer) &&
           isConstValue(op.Inputs[2], fallthrough, spec.PointerSize);
  }

bool PcodeLowerer::isX86ReturnAddressLoad(const PcodeOpView &op,
                                     const VarnodeView &returnTarget,
                                     const X86CallStackSpec &spec) {
    return op.Opcode == PcodeOpcode::Load && op.Output &&
           sameVarnode(*op.Output, returnTarget) && op.Inputs.size() == 2 &&
           isX86StackPointer(op.Inputs[1], spec);
  }

bool PcodeLowerer::suppressX86CallStackEffect(size_t start, size_t end,
                                  const X86CallStackSpec &spec) {
    std::optional<size_t> stackSubtractIndex;
    std::optional<size_t> storeIndex;
    uint64_t fallthrough = 0;

    for (size_t index = start; index < end; ++index) {
      const PcodeOpView &op = (*CurrentProgramOps)[index];
      if (!isX86StackPointerAdjust(op, PcodeOpcode::IntSub, spec) ||
          op.InstructionSize == 0) {
        continue;
      }
      stackSubtractIndex = index;
      fallthrough = op.Address + op.InstructionSize;
      break;
    }
    if (!stackSubtractIndex) {
      return false;
    }

    const VarnodeView &stackPointer =
        *(*CurrentProgramOps)[*stackSubtractIndex].Output;
    for (size_t index = *stackSubtractIndex + 1; index < end; ++index) {
      if (isX86ReturnAddressStore((*CurrentProgramOps)[index], stackPointer,
                                  fallthrough, spec)) {
        storeIndex = index;
        break;
      }
    }
    if (!storeIndex) {
      return false;
    }

    SuppressedPcodeOpIndices.insert(*stackSubtractIndex);
    SuppressedPcodeOpIndices.insert(*storeIndex);
    return true;
  }

bool PcodeLowerer::suppressX86ReturnStackEffect(size_t start, size_t end,
                                    const X86CallStackSpec &spec) {
    std::optional<size_t> returnIndex;
    for (size_t index = start; index < end; ++index) {
      if ((*CurrentProgramOps)[index].Opcode == PcodeOpcode::Return) {
        returnIndex = index;
        break;
      }
    }
    if (!returnIndex || (*CurrentProgramOps)[*returnIndex].Inputs.size() != 1) {
      return false;
    }

    const VarnodeView &returnTarget =
        (*CurrentProgramOps)[*returnIndex].Inputs[0];
    std::optional<size_t> loadIndex;
    for (size_t index = start; index < *returnIndex; ++index) {
      if (isX86ReturnAddressLoad((*CurrentProgramOps)[index], returnTarget,
                                 spec)) {
        loadIndex = index;
        break;
      }
    }
    if (!loadIndex) {
      return false;
    }

    std::optional<size_t> rspAddIndex;
    for (size_t index = *loadIndex + 1; index < *returnIndex; ++index) {
      if (isX86StackPointerAdjust((*CurrentProgramOps)[index],
                                  PcodeOpcode::IntAdd, spec)) {
        rspAddIndex = index;
        break;
      }
    }
    if (!rspAddIndex) {
      return false;
    }

    SuppressedPcodeOpIndices.insert(*loadIndex);
    SuppressedPcodeOpIndices.insert(*rspAddIndex);
    return true;
  }

void PcodeLowerer::warnX86StackPatternMiss(uint64_t address, const char *kind,
                               const X86CallStackSpec &spec) {
    llvm::errs() << "warning: " << spec.ArchName << ' ' << kind << " at 0x";
    llvm::errs().write_hex(address);
    llvm::errs() << " did not match implicit return-address stack pattern\n";
  }

void PcodeLowerer::prepareX86CallReturnStackSuppression(const PcodeProgram &program) {
    SuppressedPcodeOpIndices.clear();
    std::optional<X86CallStackSpec> spec = x86CallStackSpec(program);
    if (!spec) {
      bool hasSp = false;
      bool hasPc = false;
      bool hasX30 = false;
      bool hasX86 = false;
      for (const RegisterInfo &reg : program.Registers) {
        hasSp |= reg.Name == "sp" && reg.Size == 8;
        hasPc |= reg.Name == "pc" && reg.Size == 8;
        hasX30 |= reg.Name == "x30" && reg.Size == 8;
        hasX86 |= (reg.Name == "RSP" && reg.Size == 8) ||
                  (reg.Name == "RIP" && reg.Size == 8) ||
                  (reg.Name == "ESP" && reg.Size == 4) ||
                  (reg.Name == "EIP" && reg.Size == 4);
      }
      if (program.IsBigEndian || !hasSp || !hasPc || !hasX30 || hasX86) {
        return;
      }
      for (size_t start = 0; start < program.Ops.size();) {
        size_t end = start + 1;
        while (end < program.Ops.size() &&
               program.Ops[end].Address == program.Ops[start].Address) {
          ++end;
        }
        bool hasCall = false;
        bool hasReturn = false;
        for (size_t index = start; index < end; ++index) {
          PcodeOpcode opcode = program.Ops[index].Opcode;
          hasCall |= opcode == PcodeOpcode::Call ||
                     opcode == PcodeOpcode::CallInd;
          hasReturn |= opcode == PcodeOpcode::Return;
        }
        if (hasCall || hasReturn) {
          suppressAArch64LinkRegisterEffects(start, end, hasCall, hasReturn);
        }
        start = end;
      }
      return;
    }

    for (size_t start = 0; start < program.Ops.size();) {
      size_t end = start + 1;
      while (end < program.Ops.size() &&
             program.Ops[end].Address == program.Ops[start].Address) {
        ++end;
      }

      bool hasCall = false;
      bool hasReturn = false;
      for (size_t index = start; index < end; ++index) {
        PcodeOpcode opcode = program.Ops[index].Opcode;
        hasCall |= opcode == PcodeOpcode::Call ||
                   opcode == PcodeOpcode::CallInd;
        hasReturn |= opcode == PcodeOpcode::Return;
      }

      if (hasCall) {
        if (!suppressX86CallStackEffect(start, end, *spec)) {
          warnX86StackPatternMiss(program.Ops[start].Address, "CALL", *spec);
        }
      }
      if (hasReturn && !suppressX86ReturnStackEffect(start, end, *spec)) {
        warnX86StackPatternMiss(program.Ops[start].Address, "RET", *spec);
      }

      start = end;
    }
  }

void PcodeLowerer::suppressAArch64LinkRegisterEffects(size_t start, size_t end,
                                                      bool hasCall,
                                                      bool hasReturn) {
    if (hasCall) {
      for (size_t index = start; index < end; ++index) {
        const PcodeOpView &op = (*CurrentProgramOps)[index];
        if (op.Opcode != PcodeOpcode::Copy || !op.Output ||
            op.Inputs.size() != 1 || op.InstructionSize == 0 ||
            !isRegisterNamed(*op.Output, "x30", 8)) {
          continue;
        }
        // Sleigh expands BL/BLR as "x30 = inst_start + 4; call ...".  The
        // return-address write is the AArch64 equivalent of x86's implicit
        // return-address push and would otherwise leave a dead @x30 write
        // after every call.
        if (isConstValue(op.Inputs[0], op.Address + op.InstructionSize, 8)) {
          SuppressedPcodeOpIndices.insert(index);
        }
      }
    }
    if (hasReturn) {
      size_t returnIndex = end;
      for (size_t index = start; index < end; ++index) {
        if ((*CurrentProgramOps)[index].Opcode == PcodeOpcode::Return) {
          returnIndex = index;
          break;
        }
      }
      if (returnIndex == end) {
        return;
      }
      const PcodeOpView &returnOp = (*CurrentProgramOps)[returnIndex];
      std::optional<VarnodeView> returnTarget;
      if (returnOp.Inputs.size() == 1) {
        returnTarget = returnOp.Inputs[0];
      }
      for (size_t index = start; index < returnIndex; ++index) {
        const PcodeOpView &op = (*CurrentProgramOps)[index];
        if (op.Opcode != PcodeOpcode::Copy || !op.Output ||
            op.Inputs.size() != 1 || !op.Inputs[0].IsRegister) {
          continue;
        }
        // Sleigh expands RET as "pc = x30; return [pc]" (or "pc = Rn;
        // return [pc]").  Return itself only emits a function return; the
        // synthetic pc assignment must not turn x30 into a fake entry
        // parameter or leave a dead @pc write.
        bool writesPc = isRegisterNamed(*op.Output, "pc", 8);
        bool writesReturnTarget =
            returnTarget && sameVarnode(*op.Output, *returnTarget);
        if (writesPc || writesReturnTarget) {
          SuppressedPcodeOpIndices.insert(index);
        }
      }
    }
  }

void PcodeLowerer::prepareX86PcThunkSuppression(const PcodeProgram &program) {
    ThunkBaseWrites.clear();
    PicBaseByVarnode.clear();
    if (pcodeAddressResolver(Config).pcThunks().empty()) {
      return;
    }

    for (size_t start = 0; start < program.Ops.size();) {
      size_t end = start + 1;
      while (end < program.Ops.size() &&
             program.Ops[end].Address == program.Ops[start].Address) {
        ++end;
      }

      std::optional<uint64_t> callTarget;
      for (size_t index = start; index < end; ++index) {
        if (program.Ops[index].Opcode == PcodeOpcode::Call) {
          if (std::optional<uint64_t> target = directTarget(program.Ops[index], 0)) {
            callTarget = *target;
            break;
          }
        }
      }
      ResolvedCallTarget thunkTarget;
      if (callTarget) {
        thunkTarget =
            pcodeAddressResolver(Config).resolveDirectCall(*callTarget);
      }
      if (thunkTarget.TargetKind != ResolvedCallTarget::Kind::PcThunk) {
        start = end;
        continue;
      }
      const std::string &thunkRegister = thunkTarget.Name;

      uint64_t fallthrough =
          program.Ops[start].Address + program.Ops[start].InstructionSize;
      std::optional<size_t> addIndex;
      std::optional<VarnodeView> baseRegister;
      uint64_t immediate = 0;
      for (size_t index = end; index < program.Ops.size(); ++index) {
        const PcodeOpView &op = program.Ops[index];
        if (isTerminator(op.Opcode) || op.Opcode == PcodeOpcode::Call ||
            op.Opcode == PcodeOpcode::CallInd) {
          break;
        }
        if (op.Opcode != PcodeOpcode::IntAdd || !op.Output ||
            !op.Output->IsRegister ||
            op.Output->RegisterName != thunkRegister) {
          continue;
        }
        bool hasBaseInput = false;
        std::optional<uint64_t> constInput;
        for (const VarnodeView &input : op.Inputs) {
          if (input.IsRegister && input.RegisterName == thunkRegister) {
            hasBaseInput = true;
          } else if (input.Space == "const") {
            constInput = input.Offset;
          }
        }
        if (!hasBaseInput || !constInput) {
          continue;
        }
        addIndex = index;
        baseRegister = *op.Output;
        immediate = *constInput;
        break;
      }
      if (!addIndex || !baseRegister) {
        start = end;
        continue;
      }

      for (size_t index = start; index < end; ++index) {
        SuppressedPcodeOpIndices.insert(index);
      }
      size_t addEnd = *addIndex + 1;
      while (addEnd < program.Ops.size() &&
             program.Ops[addEnd].Address == program.Ops[*addIndex].Address) {
        ++addEnd;
      }
      for (size_t index = *addIndex; index < addEnd; ++index) {
        SuppressedPcodeOpIndices.insert(index);
      }
      ThunkBaseWrites.emplace(start,
                              std::make_pair(*baseRegister,
                                             fallthrough + immediate));
      start = end;
    }
  }

const PcodeOpView *PcodeLowerer::findProducer(const PcodeProgram &program,
                                         size_t start, size_t end,
                                         const VarnodeView &target) {
    for (size_t index = start; index < end; ++index) {
      const PcodeOpView &op = program.Ops[index];
      if (op.Output && sameVarnode(*op.Output, target)) {
        return &op;
      }
    }
    return nullptr;
  }

std::optional<X87WindowSpec>
  PcodeLowerer::classifyX87Intrinsic(const PcodeProgram &program, size_t start,
                       size_t end) {
    const std::string &mnemonic = program.Ops[start].Mnemonic;
    if (!mnemonic.empty()) {
      return classifyX87ByMnemonic(program, start, end, mnemonic);
    }
    return classifyX87ByShape(program, start, end);
  }

void PcodeLowerer::prepareSseFloatWriteMarkers(const PcodeProgram &program) {
    FloatWriteOpIndices.clear();
    for (size_t start = 0; start < program.Ops.size();) {
      size_t end = start + 1;
      while (end < program.Ops.size() &&
             program.Ops[end].Address == program.Ops[start].Address) {
        ++end;
      }
      const std::string &mnemonic = program.Ops[start].Mnemonic;
      if (!mnemonic.empty() && isSseFloatWriteMnemonic(mnemonic)) {
        for (size_t index = start; index < end; ++index) {
          const PcodeOpView &op = program.Ops[index];
          if (op.Output && op.Output->IsRegister && op.Output->RegisterName &&
              llvm::StringRef(*op.Output->RegisterName).starts_with("XMM")) {
            FloatWriteOpIndices.insert(index);
          }
        }
      }
      start = end;
    }
  }

void PcodeLowerer::prepareX87Window(const PcodeProgram &program) {
    X87Groups.clear();
    for (size_t start = 0; start < program.Ops.size();) {
      size_t end = start + 1;
      while (end < program.Ops.size() &&
             program.Ops[end].Address == program.Ops[start].Address) {
        ++end;
      }
      if (std::optional<X87WindowSpec> spec =
              classifyX87Intrinsic(program, start, end)) {
        X87Groups.emplace(start, std::move(*spec));
      } else if (!program.Ops[start].Mnemonic.empty() &&
                 touchesX87Stack(program, start, end)) {
        llvm::errs() << "warning: x87 instruction "
                     << program.Ops[start].Mnemonic << " at 0x";
        llvm::errs().write_hex(program.Ops[start].Address);
        llvm::errs() << " was not lowered into the x87 window model\n";
      }
      start = end;
    }
  }

const PcodeOpView *
  PcodeLowerer::findStackWrite(const PcodeProgram &program, size_t start, size_t end,
                 PcodeOpcode opcode, int outputIndex) {
    for (size_t index = start; index < end; ++index) {
      const PcodeOpView &op = program.Ops[index];
      if (!op.Output || !isX87StackVarnode(*op.Output) ||
          op.Opcode != opcode) {
        continue;
      }
      if (outputIndex >= 0 &&
          static_cast<int>(x87StackIndex(*op.Output)) != outputIndex) {
        continue;
      }
      return &op;
    }
    return nullptr;
  }

std::optional<uint32_t>
  PcodeLowerer::stIndexFromSt0Copy(const PcodeProgram &program, size_t start, size_t end) {
    for (size_t index = start; index < end; ++index) {
      const PcodeOpView &op = program.Ops[index];
      if (op.Opcode != PcodeOpcode::Copy || op.Inputs.size() != 1 ||
          !op.Output || !isX87StackVarnode(*op.Output) ||
          !isX87StackVarnode(op.Inputs[0]) ||
          x87StackIndex(op.Inputs[0]) != 0) {
        continue;
      }
      return x87StackIndex(*op.Output);
    }
    return std::nullopt;
  }

std::optional<uint32_t>
  PcodeLowerer::stIndexFromSt0WriteCopy(const PcodeProgram &program, size_t start,
                          size_t end) {
    for (size_t index = start; index < end; ++index) {
      const PcodeOpView &op = program.Ops[index];
      if (op.Opcode != PcodeOpcode::Copy || op.Inputs.size() != 1 ||
          !op.Output || !isX87StackVarnode(*op.Output) ||
          x87StackIndex(*op.Output) != 0 ||
          !isX87StackVarnode(op.Inputs[0])) {
        continue;
      }
      return x87StackIndex(op.Inputs[0]);
    }
    return std::nullopt;
  }

VarnodeView PcodeLowerer::stIndexVarnode(uint32_t index) {
    VarnodeView varnode;
    varnode.Space = "const";
    varnode.Offset = index;
    varnode.Size = 1;
    return varnode;
  }

} // namespace notdec::bin2llvm
