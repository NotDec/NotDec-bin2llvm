#include "PcodeToLLVMInternal.h"

namespace notdec::bin2llvm {

namespace {

llvm::ConstantInt *constantIntFromBytes(llvm::Type *type,
                                        const std::vector<uint8_t> &bytes,
                                        bool bigEndian) {
  const unsigned bitWidth = static_cast<unsigned>(bytes.size()) * 8;
  llvm::APInt value(bitWidth, 0);
  for (size_t index = 0; index < bytes.size(); ++index) {
    const unsigned shift = static_cast<unsigned>(
        (bigEndian ? bytes.size() - 1 - index : index) * 8);
    value |= llvm::APInt(bitWidth, static_cast<uint64_t>(bytes[index]))
             << shift;
  }
  return llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(type, value));
}

} // namespace

llvm::Type *PcodeLowerer::intType(uint32_t byteSize) {
    return llvm::IntegerType::get(Context, bitWidth(byteSize));
  }

llvm::Type *PcodeLowerer::floatType(uint32_t byteSize) {
    if (byteSize == 4) {
      return llvm::Type::getFloatTy(Context);
    }
    if (byteSize == 8) {
      return llvm::Type::getDoubleTy(Context);
    }
    if (byteSize == 10) {
      return llvm::Type::getX86_FP80Ty(Context);
    }
    return nullptr;
  }

uint32_t PcodeLowerer::floatByteSize(llvm::Type *type) const {
    if (type->isX86_FP80Ty()) {
      return 10;
    }
    return type->isDoubleTy() ? 8 : 4;
  }

llvm::Value *PcodeLowerer::readFloatBits(const VarnodeView &varnode, llvm::Type *floatTy) {
    return Builder.CreateBitCast(resize(read(varnode), floatByteSize(floatTy)),
                                 floatTy);
  }

void PcodeLowerer::writeFloatBits(const VarnodeView &varnode, llvm::Value *value) {
    llvm::Type *bitsTy = intType(floatByteSize(value->getType()));
    write(varnode, Builder.CreateBitCast(value, bitsTy));
  }

llvm::Value *PcodeLowerer::resize(llvm::Value *value, uint32_t byteSize) {
    llvm::Type *targetType = intType(byteSize);
    if (value->getType() == targetType) {
      return value;
    }

    unsigned sourceBits = value->getType()->getIntegerBitWidth();
    unsigned targetBits = targetType->getIntegerBitWidth();
    if (sourceBits < targetBits) {
      return Builder.CreateZExt(value, targetType);
    }
    return Builder.CreateTrunc(value, targetType);
  }

uint32_t PcodeLowerer::pointerByteSize() const {
    return static_cast<uint32_t>(Module.getDataLayout().getPointerSize());
  }

void PcodeLowerer::syncRegisterCacheBlock() {
    llvm::BasicBlock *insertBlock = Builder.GetInsertBlock();
    if (insertBlock == RegisterReadCacheBlock) {
      return;
    }
    RegisterReadCache.clear();
    RegisterReadCacheBlock = insertBlock;
    if (Registers != nullptr) {
      // "按位区间的寄存器值"同样只有块内作用域。
      Registers->clearCachedRanges();
    }
  }

void PcodeLowerer::clearCachedValues() {
  Values.clear();
  ValuesByBlock.clear();
  UniqueRanges.clear();
}

void PcodeLowerer::replaceCachedValue(llvm::Value *oldValue,
                                      llvm::Value *newValue) {
  for (auto &pair : Values) {
    if (pair.second == oldValue) {
      pair.second = newValue;
    }
  }
  for (auto &byBlock : ValuesByBlock) {
    for (auto &pair : byBlock.second) {
      if (pair.second == oldValue) {
        pair.second = newValue;
      }
    }
  }
  for (auto &entry : UniqueRanges) {
    if (entry.Value == oldValue) {
      entry.Value = newValue;
    }
  }
  for (auto &pair : NonDominatingReadValues) {
    if (pair.second == oldValue) {
      pair.second = newValue;
    }
  }
}

void PcodeLowerer::cacheValue(const VarnodeView &varnode,
                              llvm::Value *value) {
  if (varnode.Space == "unique" && varnode.Size > 0) {
    // 重叠写必须让旧的整值失效：SLEIGH 把一条 i64 拆成两次子写、或先写
    // 8 字节再写 16 字节覆盖时，旧条目不失效就会被子切片读误用。区间
    // 重叠用减法判断（两个区间重叠当且仅当较晚的起点落在另一区间内），
    // 避免 Offset + Size 的 uint64 溢出。
    for (auto it = UniqueRanges.begin(); it != UniqueRanges.end();) {
      bool overlaps =
          (varnode.Offset >= it->Offset &&
           varnode.Offset - it->Offset < it->Size) ||
          (it->Offset >= varnode.Offset &&
           it->Offset - varnode.Offset < varnode.Size);
      if (!overlaps) {
        ++it;
        continue;
      }
      VarnodeView stale{"unique", it->Offset, it->Size};
      std::string staleKey = varnodeKey(stale);
      Values.erase(staleKey);
      if (llvm::BasicBlock *block = Builder.GetInsertBlock()) {
        auto blockMap = ValuesByBlock.find(staleKey);
        if (blockMap != ValuesByBlock.end()) {
          blockMap->second.erase(block);
        }
      }
      it = UniqueRanges.erase(it);
    }
    UniqueRanges.push_back({varnode.Offset, varnode.Size, value});
  }
  const std::string key = varnodeKey(varnode);
  Values[key] = value;
  if (llvm::BasicBlock *block = Builder.GetInsertBlock()) {
    ValuesByBlock[key][block] = value;
  }
}

llvm::Value *PcodeLowerer::lookupCachedValue(const VarnodeView &varnode) {
  auto it = Values.find(varnodeKey(varnode));
  if (it != Values.end()) {
    return visibleCachedValue(varnode, it->second);
  }
  if (varnode.Space != "unique" || varnode.Size == 0) {
    return nullptr;
  }
  // 子切片读：同一 unique 临时量先以整值写过（如一条 16 字节宽指令的
  // 临时量、之后按 i64 读低/高半），时序上 SLEIGH 经常只写整值、按子
  // 切片读。找覆盖该子区间的最窄条目，抽出对应字节。
  const UniqueCachedRange *best = nullptr;
  for (const auto &entry : UniqueRanges) {
    if (entry.Size < varnode.Size || varnode.Offset < entry.Offset ||
        varnode.Offset - entry.Offset > entry.Size - varnode.Size) {
      continue;
    }
    if (best == nullptr || entry.Size < best->Size) {
      best = &entry;
    }
  }
  if (best == nullptr) {
    return nullptr;
  }
  VarnodeView covering;
  covering.Space = "unique";
  covering.Offset = best->Offset;
  covering.Size = best->Size;
  llvm::Value *whole = visibleCachedValue(covering, best->Value);
  uint64_t byteShift = varnode.Offset - best->Offset;
  if (CurrentProgram != nullptr && CurrentProgram->IsBigEndian) {
    byteShift = best->Size - byteShift - varnode.Size;
  }
  unsigned bitShift = static_cast<unsigned>(byteShift * 8);
  if (bitShift != 0) {
    whole = Builder.CreateLShr(
        whole, llvm::ConstantInt::get(whole->getType(), bitShift));
  }
  if (whole->getType() != intType(varnode.Size)) {
    whole = Builder.CreateTrunc(whole, intType(varnode.Size));
  }
  return whole;
}

// 只认被物化区间完整包含的访问：子切片读/写在槽内抽取或 RMW；跨出槽的
// 访问是另一个（更宽的）临时量，仍走原来的 SSA 缓存路径。
const PcodeLowerer::MaterializedUniqueSlot *
PcodeLowerer::findMaterializedUniqueSlot(const VarnodeView &varnode) const {
  if (varnode.Space != "unique" || varnode.Size == 0) {
    return nullptr;
  }
  for (const MaterializedUniqueSlot &slot : MaterializedUniqueSlots) {
    if (varnode.Offset < slot.Offset) {
      continue;
    }
    uint64_t rel = varnode.Offset - slot.Offset;
    if (rel <= slot.Size && varnode.Size <= slot.Size - rel) {
      return &slot;
    }
  }
  return nullptr;
}

llvm::Value *
PcodeLowerer::readMaterializedUnique(const VarnodeView &varnode,
                                     const MaterializedUniqueSlot &slot) {
  auto *load = Builder.CreateLoad(intType(slot.Size), slot.Alloca,
                                  valueName(varnode) + "_in");
  load->setAlignment(llvm::Align(1));
  uint64_t byteShift = varnode.Offset - slot.Offset;
  if (CurrentProgram != nullptr && CurrentProgram->IsBigEndian) {
    byteShift = slot.Size - byteShift - varnode.Size;
  }
  llvm::Value *value = load;
  unsigned bitShift = static_cast<unsigned>(byteShift * 8);
  if (bitShift != 0) {
    value = Builder.CreateLShr(
        value, llvm::ConstantInt::get(value->getType(), bitShift));
  }
  if (value->getType() != intType(varnode.Size)) {
    value = Builder.CreateTrunc(value, intType(varnode.Size));
  }
  return value;
}

void PcodeLowerer::writeMaterializedUnique(
    const VarnodeView &varnode, llvm::Value *value,
    const MaterializedUniqueSlot &slot) {
  if (varnode.Offset == slot.Offset && varnode.Size == slot.Size) {
    Builder.CreateStore(value, slot.Alloca)->setAlignment(llvm::Align(1));
    return;
  }
  uint64_t byteShift = varnode.Offset - slot.Offset;
  if (CurrentProgram != nullptr && CurrentProgram->IsBigEndian) {
    byteShift = slot.Size - byteShift - varnode.Size;
  }
  unsigned bitShift = static_cast<unsigned>(byteShift * 8);
  llvm::Type *slotType = intType(slot.Size);
  auto *whole = Builder.CreateLoad(slotType, slot.Alloca,
                                   valueName(varnode) + ".rmw");
  whole->setAlignment(llvm::Align(1));
  llvm::Value *inserted = Builder.CreateZExt(value, slotType);
  if (bitShift != 0) {
    inserted = Builder.CreateShl(
        inserted, llvm::ConstantInt::get(slotType, bitShift));
  }
  llvm::APInt mask = llvm::APInt::getLowBitsSet(
      slotType->getIntegerBitWidth(), bitWidth(varnode.Size));
  if (bitShift != 0) {
    mask <<= bitShift;
  }
  llvm::Value *merged = Builder.CreateOr(
      Builder.CreateAnd(whole,
                        llvm::ConstantInt::get(slotType, ~mask)),
      inserted);
  Builder.CreateStore(merged, slot.Alloca)->setAlignment(llvm::Align(1));
}

llvm::Value *PcodeLowerer::read(const VarnodeView &varnode) {
    llvm::Type *type = intType(varnode.Size);
    if (varnode.Space == "const") {
      if (varnode.Size == pointerByteSize()) {
        ResolvedConstant resolved = pcodeAddressResolver(Config).resolveConstant(
            varnode.Offset, varnode.Size, currentConstantOrigin());
        if (resolved.RefKind == ResolvedConstant::Kind::FunctionRef) {
          return Builder.CreatePtrToInt(
              getOrInsertVoidFunction(resolved.Name), type);
        }
        if (resolved.RefKind == ResolvedConstant::Kind::GlobalDataRef) {
          if (llvm::GlobalVariable *global =
                  externalDataGlobal(resolved.Name, type)) {
            llvm::Value *value = Builder.CreatePtrToInt(global, type);
            if (resolved.Offset != 0) {
              value = Builder.CreateAdd(
                  value,
                  llvm::ConstantInt::get(
                      type, static_cast<uint64_t>(resolved.Offset)));
            }
            return value;
          }
        }
      }
      return llvm::ConstantInt::get(
          type, llvm::APInt(bitWidth(varnode.Size), varnode.Offset));
    }

    if (const MaterializedUniqueSlot *slot =
            findMaterializedUniqueSlot(varnode)) {
      return readMaterializedUnique(varnode, *slot);
    }

    if (llvm::Value *cached = lookupCachedValue(varnode)) {
      return cached;
    }

    if (varnode.Space == "ram") {
      ResolvedMemorySlot slot = pcodeAddressResolver(Config).resolveStaticMemory(
          varnode.Offset, varnode.Size, /*isWrite=*/false);
      if (slot.SlotKind == ResolvedMemorySlot::Kind::CopyExternalData) {
        if (llvm::GlobalVariable *global =
                externalDataGlobal(slot.Name, type)) {
          auto *load =
              Builder.CreateLoad(type, global, valueName(varnode) + "_in");
          load->setAlignment(llvm::Align(1));
          return load;
        }
      } else if (slot.SlotKind ==
                     ResolvedMemorySlot::Kind::GotExternalData &&
                 varnode.Size == pointerByteSize()) {
        if (llvm::GlobalVariable *global =
                externalDataGlobal(slot.Name, type)) {
          return Builder.CreatePtrToInt(global, type);
        }
      }
      if (auto bytes =
              pcodeAddressResolver(Config).readReadOnlyConstantBytes(
                  varnode.Offset, varnode.Size)) {
        return constantIntFromBytes(
            type, *bytes, CurrentProgram != nullptr &&
                              CurrentProgram->IsBigEndian);
      }
      auto *address =
          llvm::ConstantInt::get(intType(pointerByteSize()), varnode.Offset);
      auto *load = Builder.CreateLoad(type, memoryPointer(address),
                                      valueName(varnode) + "_in");
      load->setAlignment(llvm::Align(1));
      return load;
    }

    if (varnode.IsRegister && Registers != nullptr) {
      // 换块就清空：缓存只在"同一块内、中间没有写/调用"时成立。
      syncRegisterCacheBlock();
      std::string key = varnodeKey(varnode);
      if (auto cached = RegisterReadCache.find(key);
          cached != RegisterReadCache.end()) {
        return cached->second;
      }
      RegisterAccess access{varnode.Space, varnode.Offset, varnode.Size,
                            varnode.RegisterName};
      bool forwarded = false;
      if (llvm::Value *value = Registers->read(Builder, access, &forwarded)) {
        // 前向读没有发指令，不是 IR 里的寄存器读，不能进窄化列表。
        if (!forwarded && access.Size > 1) {
          RegisterReads.push_back({value, access});
        }
        RegisterReadCache.emplace(std::move(key), value);
        return value;
      }
    }

    return unknownValueAt(Builder, Module, type, valueName(varnode) + "_in");
  }

std::optional<uint64_t> PcodeLowerer::sourceRam(const VarnodeView &varnode) const {
    if (varnode.Space == "ram") {
      return varnode.Offset;
    }
    auto it = SourceRamByVarnode.find(varnodeKey(varnode));
    if (it == SourceRamByVarnode.end()) {
      return std::nullopt;
    }
    return it->second;
  }

llvm::Function *
PcodeLowerer::getOrInsertVoidFunction(const std::string &name) {
    if (llvm::Function *function = Module.getFunction(name)) {
      return function;
    }
    auto *functionType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), false);
    return llvm::Function::Create(functionType,
                                  llvm::GlobalValue::ExternalLinkage, name,
                                  &Module);
  }

llvm::GlobalVariable *
PcodeLowerer::externalDataGlobal(const std::string &name, llvm::Type *type) {
    if (name.empty() || type == nullptr) {
      return nullptr;
    }
    auto cached = ExternalDataGlobals.find(name);
    if (cached != ExternalDataGlobals.end()) {
      return cached->second;
    }
    if (llvm::GlobalVariable *existing = Module.getNamedGlobal(name)) {
      ExternalDataGlobals.emplace(name, existing);
      return existing;
    }
    // No global under this name yet. A same-named Function (if any) keeps
    // its own symbol-table entry; LLVM gives the new global a unique
    // internal name and the cache above keeps later lookups stable.
    // External declaration only (@sym = external global <ty>): a `0`
    // initializer would define the global here and let the optimizer fold
    // never-written reads of it to 0.
    auto *global = new llvm::GlobalVariable(
        Module, type, /*isConstant=*/false,
        llvm::GlobalValue::ExternalLinkage, /*Initializer=*/nullptr, name);
    ExternalDataGlobals.emplace(name, global);
    return global;
  }

ConstantAddressOrigin PcodeLowerer::currentConstantOrigin() const {
    if (CurrentOp != nullptr && !CurrentOp->Mnemonic.empty()) {
      if (CurrentOp->Mnemonic == "LEA" &&
          CurrentOp->Body.find("[0x") != std::string::npos) {
        return ConstantAddressOrigin::PcRelativeLea;
      }
      return ConstantAddressOrigin::RawImmediate;
    }
    return ConstantAddressOrigin::RawImmediate;
  }

void PcodeLowerer::setSourceRam(const VarnodeView &varnode, std::optional<uint64_t> source) {
    std::string key = varnodeKey(varnode);
    if (source) {
      SourceRamByVarnode[key] = *source;
    } else {
      SourceRamByVarnode.erase(key);
    }
  }

void PcodeLowerer::write(const VarnodeView &varnode, llvm::Value *value) {
    if (varnode.IsRegister) {
      // Any register write may replace a folded PIC base; the thunk-base
      // write in lower() re-records its entry after this call returns.
      PicBaseByVarnode.clear();
    }
    SourceRamByVarnode.erase(varnodeKey(varnode));
    llvm::Value *resized = resize(value, varnode.Size);
    if (varnode.IsRegister && Registers != nullptr) {
      RegisterAccess access{varnode.Space, varnode.Offset, varnode.Size,
                            varnode.RegisterName};
      if (Registers->hasRegister(access)) {
        // 先把"块内寄存器值"对齐到当前块，再写并记录写入值。
        syncRegisterCacheBlock();
        Registers->write(Builder, access, resized, CurrentOpIsFloatWrite);
        // 任一寄存器写都可能与缓存里的读重叠（写 EAX 也要让 RAX/AX/AL 失效），
        // 一条机器指令的 p-code 只有几十个 op，整清空最简单也最安全。
        RegisterReadCache.clear();
        return;
      }
    }

    // Ghidra 的 sleigh 把静态地址的内存访问建模成 ram 空间 varnode 的读写
    // （例如 `0x5a61: (ram,0x142e0,8) = COPY (register,0x0,8)`），而不是
    // CPUI_STORE/CPUI_LOAD。这里的赋值必须落成真实 store，否则所有静态地址写入
    // 只会停留在 SSA 缓存里：函数指针表、全局计数器这类写会直接从 IR 里消失。
    // 不写回缓存，读侧继续走 load，避免跨动态写/调用读到过期的缓存值。
    if (varnode.Space == "ram") {
      ResolvedMemorySlot slot = pcodeAddressResolver(Config).resolveStaticMemory(
          varnode.Offset, varnode.Size, /*isWrite=*/true);
      if (slot.SlotKind == ResolvedMemorySlot::Kind::CopyExternalData) {
        if (llvm::GlobalVariable *global =
                externalDataGlobal(slot.Name, resized->getType())) {
          Builder.CreateStore(resized, global)->setAlignment(llvm::Align(1));
          return;
        }
      }
      llvm::Value *address = llvm::ConstantInt::get(
          intType(pointerByteSize()), varnode.Offset);
      Builder.CreateStore(resized, memoryPointer(address))
          ->setAlignment(llvm::Align(1));
      return;
    }

    if (const MaterializedUniqueSlot *slot =
            findMaterializedUniqueSlot(varnode)) {
      writeMaterializedUnique(varnode, resized, *slot);
      return;
    }

    if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(resized)) {
      instruction->setName(valueName(varnode));
    }
    cacheValue(varnode, resized);
  }

llvm::Value *PcodeLowerer::visibleCachedValue(const VarnodeView &varnode,
                                  llvm::Value *value) {
    const std::string key = varnodeKey(varnode);
    llvm::BasicBlock *block = Builder.GetInsertBlock();
    auto byBlockIt = ValuesByBlock.find(key);
    if (byBlockIt != ValuesByBlock.end()) {
      if (block != nullptr) {
        if (auto defIt = byBlockIt->second.find(block);
            defIt != byBlockIt->second.end()) {
          return resize(defIt->second, varnode.Size);
        }
      }
      if (byBlockIt->second.size() > 1 && block != nullptr) {
        llvm::Type *type = intType(varnode.Size);
        if (llvm::pred_empty(block)) {
          return unknownValueAt(Builder, Module, type,
                                valueName(varnode) + ".missing");
        }
        auto cacheKey = std::make_pair(key, block);
        auto cached = NonDominatingReadValues.find(cacheKey);
        if (cached != NonDominatingReadValues.end()) {
          return cached->second;
        }
        llvm::DominatorTree domTree(Function);
        std::map<llvm::BasicBlock *, llvm::Value *> fallbackMemo;
        std::set<llvm::BasicBlock *> fallbackDone;
        std::set<llvm::BasicBlock *> resolving;
        auto resolveByPredecessors =
            [&](auto &&self, llvm::BasicBlock *pred) -> llvm::Value * {
          auto defIt = byBlockIt->second.find(pred);
          if (defIt != byBlockIt->second.end()) {
            return defIt->second;
          }
          if (auto done = fallbackDone.find(pred);
              done != fallbackDone.end()) {
            return fallbackMemo[pred];
          }
          if (llvm::pred_empty(pred) || !resolving.insert(pred).second) {
            return nullptr;
          }
          llvm::Value *common = nullptr;
          bool conflict = false;
          for (llvm::BasicBlock *parent : llvm::predecessors(pred)) {
            llvm::Value *value = self(self, parent);
            if (value == nullptr) {
              conflict = true;
              break;
            }
            if (common == nullptr) {
              common = value;
            } else if (common != value) {
              conflict = true;
              break;
            }
          }
          resolving.erase(pred);
          fallbackDone.insert(pred);
          fallbackMemo[pred] = conflict ? nullptr : common;
          return fallbackMemo[pred];
        };
        std::vector<std::pair<llvm::BasicBlock *, llvm::Value *>> incoming;
        incoming.reserve(llvm::pred_size(block));
        llvm::Value *common = nullptr;
        bool allSame = true;
        for (llvm::BasicBlock *pred : llvm::predecessors(block)) {
          llvm::Value *predValue = nullptr;
          if (auto defIt = byBlockIt->second.find(pred);
              defIt != byBlockIt->second.end()) {
            predValue = defIt->second;
          } else if (llvm::DomTreeNode *node = domTree.getNode(pred);
                     node != nullptr) {
            for (node = node->getIDom(); node != nullptr;
                 node = node->getIDom()) {
              auto defIt = byBlockIt->second.find(node->getBlock());
              if (defIt != byBlockIt->second.end()) {
                predValue = defIt->second;
                break;
              }
            }
          } else {
            predValue = resolveByPredecessors(resolveByPredecessors, pred);
          }
          if (predValue != nullptr) {
            predValue = resize(predValue, varnode.Size);
          }
          if (predValue == nullptr) {
            predValue = unknownValueAtEnd(
                *pred, type, valueName(varnode) + ".missing");
          }
          if (incoming.empty()) {
            common = predValue;
          } else if (predValue != common) {
            allSame = false;
          }
          incoming.emplace_back(pred, predValue);
        }
        if (allSame && common != nullptr) {
          NonDominatingReadValues.emplace(cacheKey, common);
          return common;
        }
        llvm::IRBuilder<> phiBuilder(block, block->getFirstNonPHIIt());
        llvm::PHINode *phi =
            phiBuilder.CreatePHI(type, incoming.size(),
                                 valueName(varnode) + ".join");
        for (const auto &entry : incoming) {
          phi->addIncoming(entry.second, entry.first);
        }
        NonDominatingReadValues.emplace(cacheKey, phi);
        return phi;
      }
    }
    llvm::Value *resized = resize(value, varnode.Size);
    auto *instruction = llvm::dyn_cast<llvm::Instruction>(resized);
    if (instruction == nullptr || instruction->getFunction() != &Function) {
      return resized;
    }

    if (block == nullptr) {
      return resized;
    }
    bool directPredDef = instructionDefBlockIsDirectPred(*instruction, *block);
    if ((!directPredDef && instructionDominatesBlock(*instruction, *block)) ||
        (directPredDef && llvm::pred_size(block) == 1)) {
      return resized;
    }
    if (llvm::pred_empty(block)) {
      return unknownValueAt(Builder, Module, resized->getType(),
                            valueName(varnode) + ".missing");
    }

    auto singleKey = std::make_pair(key, block);
    auto cached = NonDominatingReadValues.find(singleKey);
    if (cached != NonDominatingReadValues.end()) {
      return cached->second;
    }

    llvm::IRBuilder<> phiBuilder(block, block->getFirstNonPHIIt());
    llvm::PHINode *phi =
        phiBuilder.CreatePHI(resized->getType(), llvm::pred_size(block),
                             valueName(varnode) + ".join");
    for (llvm::BasicBlock *pred : llvm::predecessors(block)) {
      llvm::Value *incoming = nullptr;
      if (pred == instruction->getParent()) {
        incoming = resized;
      } else if (!directPredDef && instructionDominatesBlock(*instruction,
                                                             *pred)) {
        incoming = resized;
      } else {
        incoming = unknownValueAtEnd(*pred, resized->getType(),
                                     valueName(varnode) + ".missing");
      }
      phi->addIncoming(incoming, pred);
    }
    NonDominatingReadValues.emplace(singleKey, phi);
    return phi;
  }

bool PcodeLowerer::instructionDefBlockIsDirectPred(llvm::Instruction &instruction,
                                       llvm::BasicBlock &block) {
    for (llvm::BasicBlock *pred : llvm::predecessors(&block)) {
      if (pred == instruction.getParent()) {
        return true;
      }
    }
    return false;
  }

bool PcodeLowerer::instructionDominatesBlock(llvm::Instruction &instruction,
                                 llvm::BasicBlock &block) {
    if (instruction.getParent() == &block) {
      llvm::Instruction *terminator = block.getTerminator();
      return terminator == nullptr || instruction.comesBefore(terminator);
    }
    llvm::DominatorTree domTree(Function);
    return domTree.dominates(instruction.getParent(), &block);
  }

llvm::Value *PcodeLowerer::unknownValueAtEnd(llvm::BasicBlock &block, llvm::Type *type,
                                 llvm::Twine name) {
    llvm::Instruction *terminator = block.getTerminator();
    if (terminator == nullptr) {
      return llvm::PoisonValue::get(type);
    }
    llvm::IRBuilder<> builder(terminator);
    return unknownValueAt(builder, Module, type, name);
  }

bool PcodeLowerer::requireInputCount(const PcodeOpView &op, size_t count,
                         std::string &errorMessage) {
    if (op.Inputs.size() == count) {
      return true;
    }

    std::ostringstream os;
    os << op.OpcodeName << " needs " << count << " inputs, got "
       << op.Inputs.size();
    errorMessage = os.str();
    return false;
  }

bool PcodeLowerer::lowerBinary(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }

    if (op.Opcode == PcodeOpcode::IntXor &&
        sameVarnode(op.Inputs[0], op.Inputs[1])) {
      write(*op.Output, llvm::ConstantInt::get(intType(op.Output->Size), 0));
      return true;
    }

    if (op.Opcode == PcodeOpcode::IntAdd) {
      // i386 PIC idiom: `lea target(%ebx), %eax` after a folded
      // get_pc_thunk base. base+disp is a link-time address, so it can
      // symbolize exactly like a PC-relative LEA constant.
      for (size_t baseIndex = 0; baseIndex < 2; ++baseIndex) {
        const VarnodeView &baseVarnode = op.Inputs[baseIndex];
        const VarnodeView &dispVarnode = op.Inputs[1 - baseIndex];
        auto baseIt = PicBaseByVarnode.find(varnodeKey(baseVarnode));
        if (baseIt == PicBaseByVarnode.end() ||
            dispVarnode.Space != "const") {
          continue;
        }
        uint64_t address = baseIt->second + dispVarnode.Offset;
        if (pointerByteSize() == 4) {
          address &= 0xffffffffULL;
        }
        ResolvedConstant resolved = pcodeAddressResolver(Config).resolveConstant(
            address, pointerByteSize(), ConstantAddressOrigin::PicBaseOffset);
        if (resolved.RefKind == ResolvedConstant::Kind::FunctionRef) {
          write(*op.Output,
                Builder.CreatePtrToInt(getOrInsertVoidFunction(resolved.Name),
                                       intType(pointerByteSize())));
          return true;
        }
        if (resolved.RefKind == ResolvedConstant::Kind::GlobalDataRef) {
          if (llvm::GlobalVariable *global = externalDataGlobal(
                  resolved.Name, intType(pointerByteSize()))) {
            llvm::Value *value =
                Builder.CreatePtrToInt(global, intType(pointerByteSize()));
            if (resolved.Offset != 0) {
              value = Builder.CreateAdd(
                  value,
                  llvm::ConstantInt::get(
                      intType(pointerByteSize()),
                      static_cast<uint64_t>(resolved.Offset)));
            }
            write(*op.Output, value);
            return true;
          }
        }
      }
    }

    llvm::Value *lhs = resize(read(op.Inputs[0]), op.Output->Size);
    llvm::Value *rhsRaw = read(op.Inputs[1]);
    llvm::Value *rhs = nullptr;
    if (op.Opcode != PcodeOpcode::IntLeft &&
        op.Opcode != PcodeOpcode::IntRight &&
        op.Opcode != PcodeOpcode::IntSRight) {
      rhs = resize(rhsRaw, op.Output->Size);
    }
    llvm::Value *result = nullptr;

    switch (op.Opcode) {
    case PcodeOpcode::IntAdd:
      result = Builder.CreateAdd(lhs, rhs);
      break;
    case PcodeOpcode::IntSub:
      result = Builder.CreateSub(lhs, rhs);
      break;
    case PcodeOpcode::IntMult:
      result = Builder.CreateMul(lhs, rhs);
      break;
    case PcodeOpcode::IntDiv:
      result = Builder.CreateUDiv(lhs, rhs);
      break;
    case PcodeOpcode::IntSDiv:
      result = Builder.CreateSDiv(lhs, rhs);
      break;
    case PcodeOpcode::IntRem:
      result = Builder.CreateURem(lhs, rhs);
      break;
    case PcodeOpcode::IntSRem:
      result = Builder.CreateSRem(lhs, rhs);
      break;
    case PcodeOpcode::IntAnd:
      result = Builder.CreateAnd(lhs, rhs);
      break;
    case PcodeOpcode::IntOr:
      result = Builder.CreateOr(lhs, rhs);
      break;
    case PcodeOpcode::IntXor:
      result = Builder.CreateXor(lhs, rhs);
      break;
    case PcodeOpcode::IntLeft:
    case PcodeOpcode::IntRight:
    case PcodeOpcode::IntSRight: {
      unsigned bitWidth = lhs->getType()->getIntegerBitWidth();
      if (auto *rhsConst = llvm::dyn_cast<llvm::ConstantInt>(rhsRaw);
          rhsConst != nullptr && rhsConst->getValue().uge(bitWidth)) {
        // Sleigh semantics for an oversized shift amount (rhs >= bitWidth):
        // INT_LEFT / INT_RIGHT produce zero, INT_SRIGHT fills with the sign
        // bit. Emitting the oversized shl/lshr/ashr would be LLVM poison and
        // let InstCombine silently delete dependent stores.
        if (op.Opcode == PcodeOpcode::IntSRight) {
          result = bitWidth > 1
                       ? Builder.CreateAShr(
                             lhs, llvm::ConstantInt::get(lhs->getType(),
                                                         bitWidth - 1))
                       : lhs;
        } else {
          result = llvm::ConstantInt::get(lhs->getType(), 0);
        }
        break;
      }
      rhs = resize(rhsRaw, op.Output->Size);
      if (op.Opcode == PcodeOpcode::IntLeft) {
        result = Builder.CreateShl(lhs, rhs);
      } else if (op.Opcode == PcodeOpcode::IntRight) {
        result = Builder.CreateLShr(lhs, rhs);
      } else {
        result = Builder.CreateAShr(lhs, rhs);
      }
      break;
    }
    default:
      return false;
    }

    write(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerCompare(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }

    uint32_t inputSize = op.Inputs[0].Size;
    llvm::Value *lhs = resize(read(op.Inputs[0]), inputSize);
    llvm::Value *rhs = resize(read(op.Inputs[1]), inputSize);
    llvm::Value *result = nullptr;

    switch (op.Opcode) {
    case PcodeOpcode::IntEqual:
      result = Builder.CreateICmpEQ(lhs, rhs);
      break;
    case PcodeOpcode::IntNotEqual:
      result = Builder.CreateICmpNE(lhs, rhs);
      break;
    case PcodeOpcode::IntLess:
      result = Builder.CreateICmpULT(lhs, rhs);
      break;
    case PcodeOpcode::IntLessEqual:
      result = Builder.CreateICmpULE(lhs, rhs);
      break;
    case PcodeOpcode::IntSLess:
      result = Builder.CreateICmpSLT(lhs, rhs);
      break;
    case PcodeOpcode::IntSLessEqual:
      result = Builder.CreateICmpSLE(lhs, rhs);
      break;
    default:
      return false;
    }

    write(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerCast(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }

    llvm::Value *input = read(op.Inputs[0]);
    llvm::Type *outputType = intType(op.Output->Size);
    llvm::Value *result = nullptr;
    if (op.Opcode == PcodeOpcode::IntZExt) {
      result = Builder.CreateZExt(input, outputType);
    } else {
      result = Builder.CreateSExt(input, outputType);
    }
    write(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerUnary(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }

    llvm::Value *input = resize(read(op.Inputs[0]), op.Output->Size);
    llvm::Value *result = nullptr;
    if (op.Opcode == PcodeOpcode::IntNegate) {
      result = Builder.CreateNot(input);
    } else if (op.Opcode == PcodeOpcode::Int2Comp) {
      result = Builder.CreateNeg(input);
    } else {
      errorMessage = "unsupported unary opcode: " + op.OpcodeName;
      return false;
    }
    write(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerSubpiece(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }
    if (op.Inputs[1].Space != "const") {
      errorMessage = "SUBPIECE offset must be constant";
      return false;
    }

    llvm::Value *input = read(op.Inputs[0]);
    uint64_t shiftBits = op.Inputs[1].Offset * 8;
    llvm::Value *shift = llvm::ConstantInt::get(input->getType(), shiftBits);
    write(*op.Output, Builder.CreateLShr(input, shift));
    return true;
  }

bool PcodeLowerer::lowerPiece(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }

    llvm::Type *outputType = intType(op.Output->Size);
    llvm::Value *high = Builder.CreateZExt(read(op.Inputs[0]), outputType);
    llvm::Value *low = Builder.CreateZExt(read(op.Inputs[1]), outputType);
    llvm::Value *shift =
        llvm::ConstantInt::get(outputType, bitWidth(op.Inputs[1].Size));
    write(*op.Output, Builder.CreateOr(Builder.CreateShl(high, shift), low));
    return true;
  }

bool PcodeLowerer::lowerCountBits(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }

    llvm::Value *input = read(op.Inputs[0]);
    llvm::Intrinsic::ID intrinsicId =
        op.Opcode == PcodeOpcode::Popcount ? llvm::Intrinsic::ctpop
                                           : llvm::Intrinsic::ctlz;
    llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
        &Module, intrinsicId, {input->getType()});
    if (op.Opcode == PcodeOpcode::Lzcount) {
      auto *zeroUndef = llvm::ConstantInt::getFalse(Context);
      write(*op.Output, Builder.CreateCall(intrinsic, {input, zeroUndef}));
    } else {
      write(*op.Output, Builder.CreateCall(intrinsic, {input}));
    }
    return true;
  }

bool PcodeLowerer::lowerCopyLike(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }
    write(*op.Output, read(op.Inputs[0]));
    return true;
  }

bool PcodeLowerer::lowerPtrAdd(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 3, errorMessage)) {
      return false;
    }
    if (op.Inputs[2].Space != "const") {
      errorMessage = "PTRADD element size must be constant";
      return false;
    }

    llvm::Value *base = resize(read(op.Inputs[0]), op.Output->Size);
    llvm::Value *index = resize(read(op.Inputs[1]), op.Output->Size);
    llvm::Value *scale =
        llvm::ConstantInt::get(base->getType(), op.Inputs[2].Offset);
    write(*op.Output, Builder.CreateAdd(base, Builder.CreateMul(index, scale)));
    return true;
  }

bool PcodeLowerer::lowerPtrSub(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }
    if (op.Inputs[1].Space != "const") {
      errorMessage = "PTRSUB offset must be constant";
      return false;
    }

    llvm::Value *base = resize(read(op.Inputs[0]), op.Output->Size);
    llvm::Value *offset =
        llvm::ConstantInt::get(base->getType(), op.Inputs[1].Offset);
    write(*op.Output, Builder.CreateAdd(base, offset));
    return true;
  }

bool PcodeLowerer::lowerSignedBorrow(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }

    llvm::Value *lhs = read(op.Inputs[0]);
    llvm::Value *rhs = resize(read(op.Inputs[1]), op.Inputs[0].Size);
    llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
        &Module, llvm::Intrinsic::ssub_with_overflow, {lhs->getType()});
    llvm::Value *call = Builder.CreateCall(intrinsic, {lhs, rhs});
    write(*op.Output, Builder.CreateExtractValue(call, 1));
    return true;
  }

bool PcodeLowerer::lowerAddOverflow(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }

    llvm::Value *lhs = read(op.Inputs[0]);
    llvm::Value *rhs = resize(read(op.Inputs[1]), op.Inputs[0].Size);
    llvm::Intrinsic::ID intrinsicId =
        op.Opcode == PcodeOpcode::IntCarry
            ? llvm::Intrinsic::uadd_with_overflow
            : llvm::Intrinsic::sadd_with_overflow;
    llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
        &Module, intrinsicId, {lhs->getType()});
    llvm::Value *call = Builder.CreateCall(intrinsic, {lhs, rhs});
    write(*op.Output, Builder.CreateExtractValue(call, 1));
    return true;
  }

bool PcodeLowerer::lowerBoolNegate(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }

    llvm::Value *input = asCondition(read(op.Inputs[0]));
    llvm::Value *result = Builder.CreateNot(input);
    write(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerBoolBinary(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }

    llvm::Value *lhs = asCondition(read(op.Inputs[0]));
    llvm::Value *rhs = asCondition(read(op.Inputs[1]));
    llvm::Value *result = nullptr;
    switch (op.Opcode) {
    case PcodeOpcode::BoolAnd:
      result = Builder.CreateAnd(lhs, rhs);
      break;
    case PcodeOpcode::BoolOr:
      result = Builder.CreateOr(lhs, rhs);
      break;
    case PcodeOpcode::BoolXor:
      result = Builder.CreateXor(lhs, rhs);
      break;
    default:
      return false;
    }
    write(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerFloatBinary(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }
    llvm::Type *floatTy = floatType(op.Output->Size);
    if (floatTy == nullptr) {
      return lowerHelperCall(op, errorMessage);
    }

    llvm::Value *lhs = readFloatBits(op.Inputs[0], floatTy);
    llvm::Value *rhs = readFloatBits(op.Inputs[1], floatTy);
    llvm::Value *result = nullptr;
    switch (op.Opcode) {
    case PcodeOpcode::FloatAdd:
      result = Builder.CreateFAdd(lhs, rhs);
      break;
    case PcodeOpcode::FloatSub:
      result = Builder.CreateFSub(lhs, rhs);
      break;
    case PcodeOpcode::FloatMult:
      result = Builder.CreateFMul(lhs, rhs);
      break;
    case PcodeOpcode::FloatDiv:
      result = Builder.CreateFDiv(lhs, rhs);
      break;
    default:
      errorMessage = "unsupported float binary opcode: " + op.OpcodeName;
      return false;
    }
    writeFloatBits(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerFloatCompare(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage)) {
      return false;
    }
    llvm::Type *floatTy = floatType(op.Inputs[0].Size);
    if (floatTy == nullptr) {
      return lowerHelperCall(op, errorMessage);
    }

    llvm::Value *lhs = readFloatBits(op.Inputs[0], floatTy);
    llvm::Value *rhs = readFloatBits(op.Inputs[1], floatTy);
    llvm::Value *result = nullptr;
    switch (op.Opcode) {
    case PcodeOpcode::FloatEqual:
      result = Builder.CreateFCmpOEQ(lhs, rhs);
      break;
    case PcodeOpcode::FloatNotEqual:
      result = Builder.CreateFCmpUNE(lhs, rhs);
      break;
    case PcodeOpcode::FloatLess:
      result = Builder.CreateFCmpOLT(lhs, rhs);
      break;
    case PcodeOpcode::FloatLessEqual:
      result = Builder.CreateFCmpOLE(lhs, rhs);
      break;
    default:
      errorMessage = "unsupported float compare opcode: " + op.OpcodeName;
      return false;
    }
    write(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerFloatNan(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }
    llvm::Type *floatTy = floatType(op.Inputs[0].Size);
    if (floatTy == nullptr) {
      return lowerHelperCall(op, errorMessage);
    }
    llvm::Value *input = readFloatBits(op.Inputs[0], floatTy);
    write(*op.Output, Builder.CreateFCmpUNO(input, input));
    return true;
  }

bool PcodeLowerer::lowerFloatUnary(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }
    llvm::Type *floatTy = floatType(op.Output->Size);
    if (floatTy == nullptr) {
      return lowerHelperCall(op, errorMessage);
    }

    llvm::Value *input = readFloatBits(op.Inputs[0], floatTy);
    llvm::Value *result = nullptr;
    if (op.Opcode == PcodeOpcode::FloatNeg) {
      result = Builder.CreateFNeg(input);
    } else if (op.Opcode == PcodeOpcode::FloatAbs) {
      llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
          &Module, llvm::Intrinsic::fabs, {floatTy});
      result = Builder.CreateCall(intrinsic, {input});
    } else if (op.Opcode == PcodeOpcode::FloatSqrt) {
      llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
          &Module, llvm::Intrinsic::sqrt, {floatTy});
      result = Builder.CreateCall(intrinsic, {input});
    } else if (op.Opcode == PcodeOpcode::FloatCeil ||
               op.Opcode == PcodeOpcode::FloatFloor ||
               op.Opcode == PcodeOpcode::FloatRound) {
      llvm::Intrinsic::ID intrinsicId = llvm::Intrinsic::not_intrinsic;
      if (op.Opcode == PcodeOpcode::FloatCeil) {
        intrinsicId = llvm::Intrinsic::ceil;
      } else if (op.Opcode == PcodeOpcode::FloatFloor) {
        intrinsicId = llvm::Intrinsic::floor;
      } else {
        intrinsicId = llvm::Intrinsic::round;
      }
      llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
          &Module, intrinsicId, {floatTy});
      result = Builder.CreateCall(intrinsic, {input});
    } else {
      errorMessage = "unsupported float unary opcode: " + op.OpcodeName;
      return false;
    }
    writeFloatBits(*op.Output, result);
    return true;
  }

bool PcodeLowerer::lowerFloatCast(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
      return false;
    }

    llvm::Type *outputFloatTy = floatType(op.Output->Size);
    if (op.Opcode == PcodeOpcode::FloatInt2Float) {
      if (outputFloatTy == nullptr) {
        return lowerHelperCall(op, errorMessage);
      }
      writeFloatBits(*op.Output,
                     Builder.CreateSIToFP(read(op.Inputs[0]), outputFloatTy));
      return true;
    }

    llvm::Type *inputFloatTy = floatType(op.Inputs[0].Size);
    if (inputFloatTy == nullptr) {
      return lowerHelperCall(op, errorMessage);
    }
    llvm::Value *input = readFloatBits(op.Inputs[0], inputFloatTy);
    if (op.Opcode == PcodeOpcode::FloatFloat2Float) {
      if (outputFloatTy == nullptr) {
        return lowerHelperCall(op, errorMessage);
      }
      writeFloatBits(*op.Output, Builder.CreateFPCast(input, outputFloatTy));
      return true;
    }
    if (op.Opcode == PcodeOpcode::FloatTrunc) {
      write(*op.Output, Builder.CreateFPToSI(input, intType(op.Output->Size)));
      return true;
    }

    errorMessage = "unsupported float cast opcode: " + op.OpcodeName;
    return false;
  }

llvm::GlobalVariable *PcodeLowerer::memoryGlobal() {
    if (Memory) {
      return Memory;
    }

    // First memory model: one external byte array.  It keeps LOAD/STORE visible
    // in IR without pretending we already understand binary sections or ABI.
    auto *byteType = llvm::Type::getInt8Ty(Context);
    auto *arrayType = llvm::ArrayType::get(byteType, 1024 * 1024);
    std::string name = "notdec_ram";
    unsigned index = 1;
    while (llvm::Value *existing = Module.getNamedValue(name)) {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(existing);
      if (global != nullptr && global->getValueType() == arrayType) {
        Memory = global;
        return Memory;
      }
      name = "notdec_ram." + std::to_string(index++);
    }
    Memory = new llvm::GlobalVariable(Module, arrayType, false,
                                      llvm::GlobalValue::ExternalLinkage,
                                      nullptr, name);
    return Memory;
  }

llvm::Value *PcodeLowerer::memoryPointer(llvm::Value *address) {
    address = resize(address, pointerByteSize());
    if (Config.MemoryModel == PcodeMemoryModel::IntToPtr) {
      return Builder.CreateIntToPtr(address, llvm::PointerType::get(Context, 0),
                                    "notdec_ram_ptr");
    }

    llvm::Value *zero = llvm::ConstantInt::get(address->getType(), 0);
    return Builder.CreateGEP(memoryGlobal()->getValueType(), memoryGlobal(),
                             {zero, address}, "notdec_ram_ptr");
  }

bool PcodeLowerer::requireConstSpaceSelector(const PcodeOpView &op,
                                 std::string &errorMessage) {
    if (!op.Inputs.empty() && op.Inputs[0].Space == "const") {
      return true;
    }

    errorMessage = op.OpcodeName + " address space selector must be const";
    return false;
  }

bool PcodeLowerer::lowerLoad(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 2, errorMessage) ||
        !requireConstSpaceSelector(op, errorMessage)) {
      return false;
    }

    llvm::Value *address = resize(read(op.Inputs[1]), pointerByteSize());
    llvm::Type *loadType = intType(op.Output->Size);
    if (auto *addressConstant = llvm::dyn_cast<llvm::ConstantInt>(address);
        addressConstant != nullptr && addressConstant->getBitWidth() <= 64) {
      const uint64_t va = addressConstant->getZExtValue();
      ResolvedMemorySlot slot = pcodeAddressResolver(Config).resolveStaticMemory(
          va, op.Output->Size, /*isWrite=*/false);
      if (slot.SlotKind == ResolvedMemorySlot::Kind::CopyExternalData) {
        if (llvm::GlobalVariable *global =
                externalDataGlobal(slot.Name, loadType)) {
          auto *load = Builder.CreateLoad(loadType, global,
                                          valueName(*op.Output) + "_in");
          load->setAlignment(llvm::Align(1));
          write(*op.Output, load);
          return true;
        }
      } else if (slot.SlotKind ==
                     ResolvedMemorySlot::Kind::GotExternalData &&
                 op.Output->Size == pointerByteSize()) {
        if (llvm::GlobalVariable *global =
                externalDataGlobal(slot.Name, loadType)) {
          write(*op.Output, Builder.CreatePtrToInt(global, loadType));
          return true;
        }
      }
      if (auto bytes = pcodeAddressResolver(Config).readReadOnlyConstantBytes(
              va, op.Output->Size)) {
        write(*op.Output,
              constantIntFromBytes(
                  loadType, *bytes,
                  CurrentProgram != nullptr && CurrentProgram->IsBigEndian));
        return true;
      }
    }
    auto *load =
        Builder.CreateLoad(loadType, memoryPointer(address),
                           valueName(*op.Output));
    load->setAlignment(llvm::Align(1));
    write(*op.Output, load);
    return true;
  }

bool PcodeLowerer::lowerStore(const PcodeOpView &op, std::string &errorMessage) {
    if (!requireInputCount(op, 3, errorMessage) ||
        !requireConstSpaceSelector(op, errorMessage)) {
      return false;
    }

    llvm::Value *address = resize(read(op.Inputs[1]), pointerByteSize());
    llvm::Value *value = read(op.Inputs[2]);
    auto *store = Builder.CreateStore(value, memoryPointer(address));
    store->setAlignment(llvm::Align(1));
    return true;
  }

bool PcodeLowerer::lowerHelperCall(const PcodeOpView &op, std::string &errorMessage) {
    llvm::Type *returnType = llvm::Type::getVoidTy(Context);
    std::string helperName = "notdec_pcode_" + op.OpcodeName + "_void";
    if (op.Output) {
      returnType = intType(op.Output->Size);
      helperName = "notdec_pcode_" + op.OpcodeName + "_i" +
                   std::to_string(bitWidth(op.Output->Size));
    }

    std::vector<llvm::Value *> args;
    args.reserve(op.Inputs.size());
    for (const VarnodeView &input : op.Inputs) {
      if (input.Space == "ram") {
        args.push_back(
            llvm::ConstantInt::get(intType(input.Size), input.Offset));
      } else {
        args.push_back(read(input));
      }
    }

    auto *helperType = llvm::FunctionType::get(returnType, {}, true);
    llvm::FunctionCallee helper =
        Module.getOrInsertFunction(helperName, helperType);
    llvm::CallInst *call = Builder.CreateCall(helper, args);
    if (!op.Output) {
      return true;
    }
    write(*op.Output, call);
    return true;
  }

llvm::CallInst *PcodeLowerer::lowerKnownVoidCall(const std::string &calleeName) {
    auto *calleeType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), false);
    llvm::FunctionCallee callee =
        Module.getOrInsertFunction(calleeName, calleeType);
    return Builder.CreateCall(callee, {});
  }

llvm::CallInst *PcodeLowerer::createUnknownVoidIndirectCall(const VarnodeView &target) {
    auto *calleeType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), false);
    auto *calleePointer =
        Builder.CreateIntToPtr(resize(read(target), pointerByteSize()),
                               llvm::PointerType::getUnqual(Context));
    return Builder.CreateCall(calleeType, calleePointer, {});
  }

bool PcodeLowerer::lowerUnknownVoidIndirectCall(const VarnodeView &target) {
    createUnknownVoidIndirectCall(target);
    return true;
  }

bool PcodeLowerer::lowerUnknownVoidIndirectTailJump(const VarnodeView &target) {
    llvm::CallInst *call = createUnknownVoidIndirectCall(target);
    call->setTailCallKind(llvm::CallInst::TCK_Tail);
    Builder.CreateRetVoid();
    return true;
  }

bool PcodeLowerer::lowerKnownVoidTailJump(const std::string &calleeName) {
    // Current native lowering has no ABI/prototype model.  For proven external
    // tail jumps, preserve the handoff to the external symbol and end this body.
    llvm::CallInst *call = lowerKnownVoidCall(calleeName);
    call->setTailCallKind(llvm::CallInst::TCK_Tail);
    Builder.CreateRetVoid();
    return true;
  }

bool PcodeLowerer::lowerCall(const PcodeOpView &op, std::string &errorMessage) {
    // Minimal inter-function lowering: when --all-confirmed has already planned
    // a symbol for this direct target, emit a real LLVM call.  Calls with a
    // modeled return value stay on the helper path until native prototype
    // recovery exists.
    if (!op.Output) {
      if (auto target = directTarget(op, 0)) {
        ResolvedCallTarget resolved =
            pcodeAddressResolver(Config).resolveDirectCall(*target);
        if (resolved.TargetKind ==
                ResolvedCallTarget::Kind::ExternalFunction ||
            resolved.TargetKind ==
                ResolvedCallTarget::Kind::InternalFunction) {
          lowerKnownVoidCall(resolved.Name);
          return true;
        }

        lowerKnownVoidCall(addressFunctionName(*target));
        return true;
      }
    }

    return lowerHelperCall(op, errorMessage);
  }

bool PcodeLowerer::lowerCallInd(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output && requireInputCount(op, 1, errorMessage)) {
      if (auto gotAddress = sourceRam(op.Inputs[0])) {
        ResolvedIndirectSlot slot =
            pcodeAddressResolver(Config).resolveIndirectSlot(*gotAddress);
        if (slot.SlotKind == ResolvedIndirectSlot::Kind::ExternalFunction ||
            slot.SlotKind ==
                ResolvedIndirectSlot::Kind::RelroInternalFunction) {
          // A RELRO slot is immutable at runtime, so its target is as
          // fixed as an external GOT slot.
          lowerKnownVoidCall(slot.Name);
          return true;
        }
      }
      return lowerUnknownVoidIndirectCall(op.Inputs[0]);
    }
    return lowerHelperCall(op, errorMessage);
  }

bool PcodeLowerer::lowerX86Movmskpd(const PcodeOpView &op, std::string &errorMessage) {
    if (!op.Output || !requireInputCount(op, 3, errorMessage)) {
      return false;
    }
    if (op.Inputs[2].Size == 0 || op.Inputs[2].Size % 8 != 0) {
      return lowerHelperCall(op, errorMessage);
    }

    llvm::Value *source = read(op.Inputs[2]);
    llvm::Value *mask = llvm::ConstantInt::get(intType(op.Output->Size), 0);
    uint32_t laneCount = op.Inputs[2].Size / 8;
    for (uint32_t lane = 0; lane < laneCount; ++lane) {
      llvm::Value *shifted = Builder.CreateLShr(
          source, llvm::ConstantInt::get(source->getType(), lane * 64 + 63));
      llvm::Value *bit = Builder.CreateTrunc(
          Builder.CreateAnd(shifted,
                            llvm::ConstantInt::get(source->getType(), 1)),
          intType(1));
      llvm::Value *wideBit = resize(bit, op.Output->Size);
      if (lane != 0) {
        wideBit =
            Builder.CreateShl(wideBit,
                              llvm::ConstantInt::get(wideBit->getType(), lane));
      }
      mask = Builder.CreateOr(mask, wideBit);
    }
    write(*op.Output, mask);
    return true;
  }

namespace {

// packssdw / packsswb 共享的 signed saturating narrowing pack：
// 先把 dst/src 的 <N x i(8*srcLaneBytes)> lane 饱和截断到宽度减半的目标 lane
// （llvm.smax 抬下界、llvm.smin 压上界），再把 dst 与 src 的截断向量按小端
// lane 顺序拼成 <2N x i(4*srcLaneBytes)>，最后 bitcast 回原整数宽度。
llvm::Value *lowerX86PackedSignedSaturate(llvm::IRBuilder<> &Builder,
                                          const PcodeOpView &op,
                                          llvm::Value *dst, llvm::Value *src,
                                          unsigned srcLaneBytes) {
    llvm::LLVMContext &context = Builder.getContext();
    const unsigned widthBytes = op.Output->Size;
    const unsigned laneCount = widthBytes / srcLaneBytes;
    const unsigned srcLaneBits = srcLaneBytes * 8;
    const unsigned dstLaneBits = srcLaneBits / 2;

    auto *srcLaneType = llvm::IntegerType::get(context, srcLaneBits);
    auto *dstLaneType = llvm::IntegerType::get(context, dstLaneBits);
    auto *srcVectorType = llvm::FixedVectorType::get(srcLaneType, laneCount);
    auto *dstVectorType = llvm::FixedVectorType::get(dstLaneType, laneCount);

    llvm::Value *dstVector = Builder.CreateBitCast(dst, srcVectorType);
    llvm::Value *srcVector = Builder.CreateBitCast(src, srcVectorType);

    const int64_t minValue = -(int64_t(1) << (dstLaneBits - 1));
    const int64_t maxValue = (int64_t(1) << (dstLaneBits - 1)) - 1;
    auto *minSplat = llvm::ConstantVector::getSplat(
        srcVectorType->getElementCount(),
        llvm::ConstantInt::getSigned(srcLaneType, minValue));
    auto *maxSplat = llvm::ConstantVector::getSplat(
        srcVectorType->getElementCount(),
        llvm::ConstantInt::getSigned(srcLaneType, maxValue));

    auto clampLanes = [&](llvm::Value *vector) {
      llvm::Value *raised = Builder.CreateIntrinsic(
          llvm::Intrinsic::smax,
          llvm::ArrayRef<llvm::Type *>{srcVectorType},
          llvm::ArrayRef<llvm::Value *>{vector, minSplat});
      llvm::Value *lowered = Builder.CreateIntrinsic(
          llvm::Intrinsic::smin,
          llvm::ArrayRef<llvm::Type *>{srcVectorType},
          llvm::ArrayRef<llvm::Value *>{raised, maxSplat});
      return Builder.CreateTrunc(lowered, dstVectorType);
    };

    llvm::Value *dstClamped = clampLanes(dstVector);
    llvm::Value *srcClamped = clampLanes(srcVector);

    std::vector<int> mask;
    mask.reserve(laneCount * 2);
    for (unsigned lane = 0; lane < laneCount; ++lane) {
      mask.push_back(static_cast<int>(lane));
    }
    for (unsigned lane = 0; lane < laneCount; ++lane) {
      mask.push_back(static_cast<int>(laneCount + lane));
    }
    llvm::Value *packed =
        Builder.CreateShuffleVector(dstClamped, srcClamped, mask);
    return Builder.CreateBitCast(packed,
                                 llvm::IntegerType::get(context, widthBytes * 8));
  }

} // namespace

std::string PcodeLowerer::userOpName(uint64_t index) const {
    if (CurrentProgram == nullptr ||
        index >= CurrentProgram->UserOpNames.size()) {
      return {};
    }
    return CurrentProgram->UserOpNames[index];
  }

bool PcodeLowerer::isUserOp(const PcodeOpView &op, llvm::StringRef name,
                uint64_t index) const {
    if (op.Inputs.empty() || op.Inputs[0].Space != "const") {
      return false;
    }
    std::string resolved = userOpName(op.Inputs[0].Offset);
    return resolved.empty() ? op.Inputs[0].Offset == index : resolved == name;
  }

bool PcodeLowerer::lowerUnknownUserOp(const PcodeOpView &op, std::string &errorMessage) {
    uint64_t index = op.Inputs.empty() ? 0 : op.Inputs[0].Offset;
    std::string name = userOpName(index);
    std::string safeName =
        name.empty() ? "unknown_" + std::to_string(index) : name;
    for (char &c : safeName) {
      if (!llvm::isAlnum(c) && c != '_' && c != '.') {
        c = '_';
      }
    }
    std::string helperName = "notdec.register.userop." + safeName;

    llvm::Type *returnType = llvm::Type::getVoidTy(Context);
    if (op.Output) {
      returnType = intType(op.Output->Size);
      helperName += ".i" + std::to_string(bitWidth(op.Output->Size));
    }

    std::vector<llvm::Value *> args;
    std::vector<llvm::Type *> argTypes;
    for (size_t i = 1; i < op.Inputs.size(); ++i) {
      const VarnodeView &input = op.Inputs[i];
      args.push_back(input.Space == "ram"
                         ? llvm::ConstantInt::get(intType(input.Size),
                                                  input.Offset)
                         : read(input));
      argTypes.push_back(args.back()->getType());
      helperName += ".i" + std::to_string(bitWidth(input.Size));
    }

    auto *helperType = llvm::FunctionType::get(returnType, argTypes, false);
    llvm::FunctionCallee helper =
        Module.getOrInsertFunction(helperName, helperType);
    warnUnsupportedUserOp(index, name, op.Address, helperName);
    llvm::CallInst *call = Builder.CreateCall(helper, args);
    if (!op.Output) {
      return true;
    }
    write(*op.Output, call);
    return true;
  }

void PcodeLowerer::warnUnsupportedUserOp(uint64_t index, const std::string &name,
                             uint64_t address, const std::string &helperName) {
    // 同一条指令在一个二进制里会出现很多次，每个 userop 只提示一次。
    static std::set<std::string> warned;
    std::string key = std::to_string(index) + ":" + name;
    if (!warned.insert(key).second) {
      return;
    }
    llvm::errs() << "warning: unsupported Sleigh userop " << index;
    if (!name.empty()) {
      llvm::errs() << " (" << name << ")";
    }
    llvm::errs() << " at 0x";
    llvm::errs().write_hex(address);
    llvm::errs() << "; emitted " << helperName
                 << " placeholder - add semantic support in "
                    "PcodeToLLVM.cpp lowerCallOther\n";
  }

bool PcodeLowerer::lowerCallOther(const PcodeOpView &op, std::string &errorMessage) {
    // ud2/ud1 在 Sleigh 里编译成 CALLOTHER("invalidInstructionException")
    // + BRANCHIND：BRANCHIND 把 userop 的返回值当成后续跳转目标。真实语义是
    // 必然 trap（不返回），不能 lower 成“调用占位函数、再间接 tail call 它”。
    if (isUserOp(op, "invalidInstructionException", 77)) {
      llvm::Function *trap = llvm::Intrinsic::getOrInsertDeclaration(
          &Module, llvm::Intrinsic::trap);
      Builder.CreateCall(trap);
      Builder.CreateUnreachable();
      return true;
    }

    // rdtsc 有现成的 LLVM intrinsic 对应，直接映射。
    if (op.Output && requireInputCount(op, 1, errorMessage) &&
        isUserOp(op, "rdtsc", 77)) {
      llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
          &Module, llvm::Intrinsic::readcyclecounter);
      write(*op.Output, resize(Builder.CreateCall(intrinsic, {}), op.Output->Size));
      return true;
    }

    // x86 LOCK/UNLOCK are Sleigh userops around normal memory P-Code.  The
    // read/write ops still carry the value semantics, so keep only that part.
    if (!op.Output && requireInputCount(op, 1, errorMessage) &&
        (isUserOp(op, "LOCK", 17) || isUserOp(op, "UNLOCK", 18))) {
      return true;
    }

    // Ghidra x86 emits MOVMSKPD as a userop.  The operation extracts the sign
    // bit of each packed double lane into the low bits of the integer result.
    if (op.Output && !op.Inputs.empty() && isUserOp(op, "MOVMSKPD", 128)) {
      return lowerX86Movmskpd(op, errorMessage);
    }

    // x86 SSE/MMX packssdw/packsswb: signed saturating narrowing pack, native
    // vector lowering instead of an opaque userop placeholder call.  Shape
    // mismatches (operand count / lane width) conservatively fall back to the
    // unknown-userop placeholder.
    if (op.Output && !op.Inputs.empty()) {
      const bool isPackssdw = isUserOp(op, "packssdw", 131);
      const bool isPacksswb = isUserOp(op, "packsswb", 130);
      if (isPackssdw || isPacksswb) {
        const unsigned srcLaneBytes = isPackssdw ? 4 : 2;
        const uint32_t widthBytes = op.Output->Size;
        if (op.Inputs.size() == 3 && widthBytes > 0 &&
            widthBytes % srcLaneBytes == 0 &&
            op.Inputs[1].Size == widthBytes &&
            op.Inputs[2].Size == widthBytes) {
          llvm::Value *dst = read(op.Inputs[1]);
          llvm::Value *src = read(op.Inputs[2]);
          write(*op.Output, lowerX86PackedSignedSaturate(
                                Builder, op, dst, src, srcLaneBytes));
          return true;
        }
        return lowerUnknownUserOp(op, errorMessage);
      }
    }

    // x86 SSE2 pshuflw (Sleigh userop 155) / pshufhw (Sleigh userop 154):
    // shuffle four 16-bit words of src according to imm8 while copying the
    // other four words of src unchanged.  pshuflw selects the low four words
    // and copies the high four; pshufhw copies the low four and selects the
    // high four.  The old dst operand (Inputs[1]) is only the overwritten
    // destination and does not contribute to the result.  Shape mismatches or
    // a non-constant imm8 conservatively fall back to the unknown-userop
    // placeholder.
    const bool isPshuflw = isUserOp(op, "pshuflw", 155);
    const bool isPshufhw = isUserOp(op, "pshufhw", 154);
    if (isPshuflw || isPshufhw) {
      if (!op.Output || op.Output->Size != 16 || op.Inputs.size() != 4 ||
          op.Inputs[1].Size != 16 || op.Inputs[2].Size != 16 ||
          op.Inputs[3].Size == 0) {
        return lowerUnknownUserOp(op, errorMessage);
      }
      // 真实 SLEIGH pshuflw 的 imm8 恒为 const varnode；非常量直接回退，
      // 不在此处投机读操作数，避免产生多余的 dead load / unknown 副作用。
      if (op.Inputs[3].Space != "const") {
        return lowerUnknownUserOp(op, errorMessage);
      }
      const uint64_t imm8 = op.Inputs[3].Offset & 0xff;

      llvm::Type *wordVectorType =
          llvm::FixedVectorType::get(llvm::IntegerType::get(Context, 16), 8);
      llvm::Value *src = read(op.Inputs[2]);
      llvm::Value *srcWords = Builder.CreateBitCast(src, wordVectorType);
      std::vector<int> mask;
      if (isPshufhw) {
        mask = {
            0,
            1,
            2,
            3,
            4 + static_cast<int>(imm8 & 3),
            4 + static_cast<int>((imm8 >> 2) & 3),
            4 + static_cast<int>((imm8 >> 4) & 3),
            4 + static_cast<int>((imm8 >> 6) & 3),
        };
      } else {
        mask = {
            static_cast<int>(imm8 & 3),
            static_cast<int>((imm8 >> 2) & 3),
            static_cast<int>((imm8 >> 4) & 3),
            static_cast<int>((imm8 >> 6) & 3),
            4,
            5,
            6,
            7,
        };
      }
      llvm::Value *shuffled = Builder.CreateShuffleVector(
          srcWords, llvm::PoisonValue::get(wordVectorType), mask);
      write(*op.Output,
            Builder.CreateBitCast(shuffled, intType(op.Output->Size)));
      return true;
    }

    // 其余 userop 还没建模：专用命名占位 + warning。
    return lowerUnknownUserOp(op, errorMessage);
  }

bool PcodeLowerer::lowerOp(const PcodeOpView &op, std::string &errorMessage) {
    switch (op.Opcode) {
    case PcodeOpcode::Copy:
      if (!op.Output || !requireInputCount(op, 1, errorMessage)) {
        return false;
      }
      {
        std::optional<uint64_t> source = sourceRam(op.Inputs[0]);
        write(*op.Output, read(op.Inputs[0]));
        setSourceRam(*op.Output, source);
      }
      return true;
    case PcodeOpcode::Load:
      return lowerLoad(op, errorMessage);
    case PcodeOpcode::Store:
      return lowerStore(op, errorMessage);
    case PcodeOpcode::Call:
    case PcodeOpcode::CallInd:
    case PcodeOpcode::CallOther:
      // 调用会隐式改写 caller-saved 寄存器，寄存器读缓存必须失效。
      PicBaseByVarnode.clear();
      RegisterReadCache.clear();
      if (Registers != nullptr) {
        Registers->clearCachedRanges();
      }
      if (op.Opcode == PcodeOpcode::Call) {
        return lowerCall(op, errorMessage);
      }
      if (op.Opcode == PcodeOpcode::CallInd) {
        return lowerCallInd(op, errorMessage);
      }
      return lowerCallOther(op, errorMessage);
    case PcodeOpcode::Branch:
    case PcodeOpcode::BranchInd:
    case PcodeOpcode::CBranch:
    case PcodeOpcode::Return:
      errorMessage = op.OpcodeName + " appeared in non-terminator position";
      return false;
    case PcodeOpcode::IntAdd:
    case PcodeOpcode::IntSub:
    case PcodeOpcode::IntMult:
    case PcodeOpcode::IntDiv:
    case PcodeOpcode::IntSDiv:
    case PcodeOpcode::IntRem:
    case PcodeOpcode::IntSRem:
    case PcodeOpcode::IntAnd:
    case PcodeOpcode::IntOr:
    case PcodeOpcode::IntXor:
    case PcodeOpcode::IntLeft:
    case PcodeOpcode::IntRight:
    case PcodeOpcode::IntSRight:
      return lowerBinary(op, errorMessage);
    case PcodeOpcode::IntEqual:
    case PcodeOpcode::IntNotEqual:
    case PcodeOpcode::IntLess:
    case PcodeOpcode::IntSLess:
    case PcodeOpcode::IntLessEqual:
    case PcodeOpcode::IntSLessEqual:
      return lowerCompare(op, errorMessage);
    case PcodeOpcode::IntZExt:
    case PcodeOpcode::IntSExt:
      return lowerCast(op, errorMessage);
    case PcodeOpcode::IntNegate:
    case PcodeOpcode::Int2Comp:
      return lowerUnary(op, errorMessage);
    case PcodeOpcode::Cast:
    case PcodeOpcode::Indirect:
      return lowerCopyLike(op, errorMessage);
    case PcodeOpcode::Piece:
      return lowerPiece(op, errorMessage);
    case PcodeOpcode::Subpiece:
      return lowerSubpiece(op, errorMessage);
    case PcodeOpcode::PtrAdd:
      return lowerPtrAdd(op, errorMessage);
    case PcodeOpcode::PtrSub:
      return lowerPtrSub(op, errorMessage);
    case PcodeOpcode::Popcount:
    case PcodeOpcode::Lzcount:
      return lowerCountBits(op, errorMessage);
    case PcodeOpcode::IntCarry:
    case PcodeOpcode::IntSCarry:
      return lowerAddOverflow(op, errorMessage);
    case PcodeOpcode::IntSBorrow:
      return lowerSignedBorrow(op, errorMessage);
    case PcodeOpcode::BoolNegate:
      return lowerBoolNegate(op, errorMessage);
    case PcodeOpcode::BoolAnd:
    case PcodeOpcode::BoolOr:
    case PcodeOpcode::BoolXor:
      return lowerBoolBinary(op, errorMessage);
    case PcodeOpcode::FloatEqual:
    case PcodeOpcode::FloatNotEqual:
    case PcodeOpcode::FloatLess:
    case PcodeOpcode::FloatLessEqual:
      return lowerFloatCompare(op, errorMessage);
    case PcodeOpcode::FloatNan:
      return lowerFloatNan(op, errorMessage);
    case PcodeOpcode::FloatAdd:
    case PcodeOpcode::FloatDiv:
    case PcodeOpcode::FloatMult:
    case PcodeOpcode::FloatSub:
      return lowerFloatBinary(op, errorMessage);
    case PcodeOpcode::FloatInt2Float:
    case PcodeOpcode::FloatFloat2Float:
    case PcodeOpcode::FloatTrunc:
      return lowerFloatCast(op, errorMessage);
    case PcodeOpcode::FloatNeg:
    case PcodeOpcode::FloatAbs:
    case PcodeOpcode::FloatSqrt:
    case PcodeOpcode::FloatCeil:
    case PcodeOpcode::FloatFloor:
    case PcodeOpcode::FloatRound:
      return lowerFloatUnary(op, errorMessage);
    case PcodeOpcode::SegmentOp:
    case PcodeOpcode::CpoolRef:
    case PcodeOpcode::New:
    case PcodeOpcode::Insert:
    case PcodeOpcode::Extract:
      return lowerHelperCall(op, errorMessage);
    case PcodeOpcode::Multiequal:
      errorMessage = "MULTIEQUAL is not expected in raw Sleigh P-Code";
      return false;
    case PcodeOpcode::Unsupported:
      break;
    }

    errorMessage = "unsupported p-code opcode: " + op.OpcodeName;
    return false;
  }

} // namespace notdec::bin2llvm
