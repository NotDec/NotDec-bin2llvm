#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"

#include "core/NotDecMetadata.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/PromoteMemToReg.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {
namespace {

struct StackFrameAddressValue {
  llvm::Instruction *Instruction = nullptr;
  int64_t Offset = 0;
};

bool accessMatchesRegister(const llvm::MDNode *access,
                           llvm::StringRef registerName) {
  return nativeMetadataMatchesRegister(access, registerName);
}

std::string registerName(const llvm::GlobalVariable &global) {
  return nativeRegisterName(global);
}

bool isRegisterAccess(const llvm::Instruction &inst,
                      llvm::StringRef registerName) {
  return accessMatchesRegister(inst.getMetadata("notdec.register.access"),
                               registerName);
}

bool loadReadsRegister(const llvm::LoadInst &load,
                       llvm::StringRef wantedRegister) {
  if (isRegisterAccess(load, wantedRegister)) {
    return true;
  }
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      load.getPointerOperand()->stripPointerCasts());
  return global != nullptr &&
         global->getMetadata("notdec.register") != nullptr &&
         registerName(*global) == wantedRegister;
}

bool valueUsesRegisterLoad(llvm::Value &value, llvm::StringRef registerName,
                           unsigned depth = 0) {
  if (depth >= 12) {
    return false;
  }
  llvm::Value *stripped = value.stripPointerCasts();
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(stripped)) {
    return loadReadsRegister(*load, registerName);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(stripped)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (valueUsesRegisterLoad(*incoming, registerName, depth + 1)) {
        return true;
      }
    }
    return false;
  }
  auto *op = llvm::dyn_cast<llvm::Operator>(stripped);
  if (op == nullptr) {
    return false;
  }
  for (llvm::Value *operand : op->operands()) {
    if (valueUsesRegisterLoad(*operand, registerName, depth + 1)) {
      return true;
    }
  }
  return false;
}

llvm::Value *createStackFramePointer(llvm::IRBuilder<> &builder,
                                     llvm::AllocaInst &storage,
                                     int64_t frameLow, int64_t offset,
                                     llvm::StringRef name) {
  llvm::Type *indexType =
      storage.getModule()->getDataLayout().getIndexType(storage.getType());
  llvm::Value *byteOffset = llvm::ConstantInt::get(
      indexType, static_cast<uint64_t>(offset - frameLow));
  return builder.CreateInBoundsGEP(llvm::Type::getInt8Ty(storage.getContext()),
                                   &storage, byteOffset, name);
}

std::optional<uint64_t> memoryAccessSize(const llvm::DataLayout &layout,
                                         const llvm::Instruction &instruction) {
  llvm::Type *type = nullptr;
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    type = load->getType();
  } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
    type = store->getValueOperand()->getType();
  }
  if (type == nullptr) {
    return std::nullopt;
  }
  llvm::TypeSize size = layout.getTypeStoreSize(type);
  return size.isScalable() ? std::nullopt
                           : std::optional<uint64_t>(size.getFixedValue());
}

// Recover the native frame alloca created by an earlier stack rewrite.  Its
// byte count is the absolute value of the lowest native offset, so later
// cleanup passes can reuse the same allocation instead of shadowing it with a
// second, non-aliasing alloca.  The current pipeline creates exactly one such
// alloca per function; if the IR contains anything else, stay conservative and
// let the caller skip this function.
struct NativeStackFrameAllocaInfo {
  llvm::AllocaInst *Storage = nullptr;
  int64_t FrameLow = 0;
  bool Ambiguous = false;
};

NativeStackFrameAllocaInfo findNativeStackFrameAlloca(llvm::Function &function) {
  NativeStackFrameAllocaInfo result;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &instruction : block) {
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
      if (alloca == nullptr ||
          !isNativeStackAlloca(*alloca, /*includeAligned=*/false,
                               /*includeShadow=*/false)) {
        continue;
      }
      if (result.Storage != nullptr) {
        result.Ambiguous = true;
        return result;
      }
      auto *arrayType =
          llvm::dyn_cast<llvm::ArrayType>(alloca->getAllocatedType());
      auto *count =
          llvm::dyn_cast_or_null<llvm::ConstantInt>(alloca->getArraySize());
      if (arrayType == nullptr || count == nullptr ||
          !arrayType->getElementType()->isIntegerTy(8)) {
        result.Ambiguous = true;
        return result;
      }
      // IRBuilder makes the allocated type [N x i8] and leaves the explicit
      // alloca array-size operand at its default of one.  Recover N from the
      // allocated type; keep the operand multiplication for completeness.
      const llvm::APInt &countValue = count->getValue();
      if (countValue.getActiveBits() > 64) {
        result.Ambiguous = true;
        return result;
      }
      uint64_t elementCount = arrayType->getNumElements();
      uint64_t allocaCount = countValue.getZExtValue();
      if (allocaCount == 0 ||
          elementCount >
              std::numeric_limits<uint64_t>::max() / allocaCount) {
        result.Ambiguous = true;
        return result;
      }
      uint64_t size = elementCount * allocaCount;
      if (size == 0 ||
          size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        result.Ambiguous = true;
        return result;
      }
      result.Storage = alloca;
      result.FrameLow = -static_cast<int64_t>(size);
    }
  }
  return result;
}

// ===== 帧指针 load 折叠：按编译器模型匹配 =====
//
// 编译器怎么用 RBP（llvm-source）：
//   - X86RegisterInfo::getFrameRegister: return hasFP(MF) ? FramePtr : StackPtr;
//     即"哪个寄存器当帧基址"是整函数属性，不存在函数中间换基址。
//   - X86FrameLowering::hasFPImpl 全是整函数条件（可变长栈对象、取过帧地址、
//     强制带帧指针……）。
//   - 用帧指针时 RBP 被保留，不参与寄存器分配：
//     X86FrameLowering.cpp: assert(MF.getRegInfo().isReserved(MachineFramePtr) &&
//                                  "FP reserved");
//   所以机器码里对 RBP 的写只有两种：
//     序言: push %rbp                → store (load @RBP), [rsp-8]   （保存调用方值）
//           mov %rbp, %rsp / lea     → store (load @RSP), @RBP     （设置帧基址）
//     收尾: mov %rsp, %rbp; pop %rbp → @RBP = load [rbp-8]         （恢复调用方值）
//           （或 leave）
//   不用帧指针的函数则一次设置都没有，RBP 是一个普通 callee-saved 寄存器。
//
// 于是不需要逐点数据流，四条判据就够：
//   1) 分类：值为 RSP 派生的 store 是"设置"，其余（收尾恢复、partial_write、
//      认不出的 store）是"其它写"；
//   2) 设置必须唯一（编译器模型保证整函数只有一个帧基址）；不唯一就整函数不折；
//   3) "其它写"之后可达的块里不折；写所在块内按指令顺序判断；
//   4) 其余位置只要设置支配这条 load，load 读的就是设置的值。
// 支配 + 可达性保证：每条到该 load 的路径都经过设置，且没有别的写能到达它。
//
// 代码假设（每条不成立时都只是"少折"，不会折错）：
//   - 一个函数只用一种帧基址；多个设置、或设置被别的写夹住 → 整函数不折；
//   - 调用不会改帧指针（ABI callee-saved，项目统一假设）；
//   - 认不出的写一律算写：partial_write 到帧指针、没有访问元数据的 store 都算，
//     避免旧实现"看不见的写 → 拿过期值替换"；
//   - 毒化是块级的：收尾块可达的块里，即使某条具体路径不经过恢复也不折。
// 匹配不上就保留 raw load，交给后面的 pass。
//
// 对不认识的写一律当"其它写"：partial_write 到帧指针、没有访问元数据的 store
// 都算写。这比旧实现更保守（旧实现只认带元数据的 store，可能拿过期值替换）。

llvm::GlobalVariable *findFramePointerGlobal(llvm::Module &module,
                                             llvm::StringRef name) {
  llvm::GlobalVariable *result = nullptr;
  for (llvm::GlobalVariable &global : module.globals()) {
    if (registerName(global) != name) {
      continue;
    }
    if (result != nullptr && result != &global) {
      return nullptr;
    }
    result = &global;
  }
  return result;
}

// 该指令是否写帧指针寄存器。store 以指针为准，同时保留访问元数据判据（防止
// 换过拼写的别名全局）；partial_write helper 按参数里的全局判断。
bool isFramePointerWrite(llvm::Instruction &instruction,
                         llvm::GlobalVariable *framePointer,
                         llvm::StringRef frameRegisterName) {
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
    return store->getPointerOperand()->stripPointerCasts() == framePointer ||
           isRegisterAccess(*store, frameRegisterName);
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    if (std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call)) {
      return partial->Global == framePointer;
    }
  }
  return false;
}

bool isFramePointerSetter(llvm::Instruction &instruction,
                          llvm::StringRef stackRegisterName) {
  auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
  return store != nullptr &&
         valueUsesRegisterLoad(*store->getValueOperand(), stackRegisterName);
}

uint64_t replaceFramePointerLoads(llvm::Function &function,
                                  llvm::StringRef frameRegisterName,
                                  llvm::StringRef stackRegisterName) {
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return 0;
  }
  llvm::GlobalVariable *framePointer =
      findFramePointerGlobal(*module, frameRegisterName);
  if (framePointer == nullptr) {
    return 0;
  }

  // 1) 收集写：值为 RSP 派生的 store 是"设置"，其余（收尾恢复、partial_write、
  //    认不出的 store）是"其它写"。
  llvm::SmallVector<llvm::Instruction *, 4> setters;
  llvm::SmallPtrSet<llvm::BasicBlock *, 8> otherWriteBlocks;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &instruction : block) {
      if (!isFramePointerWrite(instruction, framePointer, frameRegisterName)) {
        continue;
      }
      if (isFramePointerSetter(instruction, stackRegisterName)) {
        setters.push_back(&instruction);
      } else {
        otherWriteBlocks.insert(&block);
      }
    }
  }
  // 编译器模型保证"设置"只有一次（序言里的 mov rbp, rsp / lea）：RBP 要么整
  // 函数是帧指针，要么完全不是。不是唯一就不折——多条路径给出不同帧基址时，
  // 逐点判断要回到数据流，不值得。
  if (setters.size() != 1) {
    return 0;
  }
  llvm::Instruction *setter = setters.front();

  // 2) "其它写"之后可达的块里帧基址已不可信。写所在块本身按块内指令顺序处理
  //    （写之前的 load 仍可折），所以 BFS 从写所在块的后继开始。
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> poisoned;
  llvm::SmallVector<llvm::BasicBlock *, 16> worklist;
  auto poisonSuccessors = [&](llvm::BasicBlock *block) {
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      if (poisoned.insert(successor).second) {
        worklist.push_back(successor);
      }
    }
  };
  for (llvm::BasicBlock *block : otherWriteBlocks) {
    poisonSuccessors(block);
  }
  while (!worklist.empty()) {
    poisonSuccessors(worklist.pop_back_val());
  }

  // 3) 唯一设置支配 load、且没有其它写能达到它时，load 读的就是设置的值。
  llvm::DominatorTree dominatorTree(function);
  llvm::Value *frameBaseValue =
      llvm::cast<llvm::StoreInst>(setter)->getValueOperand();
  std::vector<llvm::LoadInst *> deadLoads;
  for (llvm::BasicBlock &block : function) {
    bool blocked = poisoned.count(&block) != 0;
    for (llvm::Instruction &instruction : block) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        if (!blocked && loadReadsRegister(*load, frameRegisterName) &&
            dominatorTree.dominates(setter, load)) {
          load->replaceAllUsesWith(frameBaseValue);
          deadLoads.push_back(load);
        }
        continue;
      }
      if (!isFramePointerWrite(instruction, framePointer, frameRegisterName)) {
        continue;
      }
      // 设置之后又变回帧基址；其它写之后本块内的 load 不再折。
      blocked = &instruction != setter;
    }
  }

  for (llvm::LoadInst *load : deadLoads) {
    load->eraseFromParent();
  }
  return deadLoads.size();
}

std::vector<std::string> framePointerRegisterNames(const NativeAbiSpec &abi) {
  std::vector<std::string> names;
  for (const NativeAbiEffect &effect : abi.Effects) {
    if (effect.Kind == NativeAbiEffectKind::Unaffected &&
        effect.Storage.Kind == NativeAbiStorageKind::Register &&
        (effect.Storage.Name == "RBP" || effect.Storage.Name == "EBP" ||
         effect.Storage.Name == "BP" || effect.Storage.Name == "x29")) {
      names.push_back(effect.Storage.Name);
    }
  }
  return names;
}

bool isFramePointerRegisterName(llvm::StringRef name) {
  return name == "RBP" || name == "EBP" || name == "BP" || name == "x29";
}

bool valueFeedsStackPointerStore(llvm::Value &value,
                                 llvm::GlobalVariable &stackPointer,
                                 std::set<llvm::Value *> &seen) {
  if (!seen.insert(&value).second) {
    return false;
  }
  for (llvm::User *user : value.users()) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
    if (store != nullptr && store->getValueOperand() == &value &&
        store->getPointerOperand()->stripPointerCasts() == &stackPointer) {
      return true;
    }
    auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
    if (instruction != nullptr &&
        (llvm::isa<llvm::BinaryOperator>(instruction) ||
         llvm::isa<llvm::CastInst>(instruction) ||
         llvm::isa<llvm::PHINode>(instruction) ||
         llvm::isa<llvm::SelectInst>(instruction))) {
      if (valueFeedsStackPointerStore(*instruction, stackPointer, seen)) {
        return true;
      }
    }
  }
  return false;
}

bool valueFeedsEntryStackInput(llvm::Value &value,
                               const NativeStackAddressAnalysis &addresses,
                               std::set<llvm::Value *> &seen) {
  if (!seen.insert(&value).second) {
    return false;
  }
  for (llvm::User *user : value.users()) {
    auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
    if (instruction == nullptr) {
      continue;
    }
    std::optional<NativeStackAddress> address;
    if (llvm::isa<llvm::IntToPtrInst>(instruction)) {
      address = addresses.addressForPointer(instruction);
    } else if (instruction->getType()->isIntegerTy()) {
      address = addresses.addressForIntegerValue(instruction);
    }
    if (address && address->Kind == NativeStackAddressKind::EntryStackPointer &&
        address->Offset >= 0) {
      return true;
    }
    if (llvm::isa<llvm::BinaryOperator>(instruction) ||
        llvm::isa<llvm::CastInst>(instruction) ||
        llvm::isa<llvm::PHINode>(instruction) ||
        llvm::isa<llvm::SelectInst>(instruction)) {
      if (valueFeedsEntryStackInput(*instruction, addresses, seen)) {
        return true;
      }
    }
  }
  return false;
}

// A frame can only be observed outside its own function through a call: a
// callee reads it via a pointer the register model may have rebuilt as an
// unknown clobber.  Without any call the frame provably stays local, so its
// dead stores keep the plain liveness rule and no marker is needed.
bool functionCanObserveFrame(llvm::Function &function) {
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &instruction : block) {
      if (llvm::isa<llvm::CallBase>(&instruction)) {
        return true;
      }
    }
  }
  return false;
}

// The rewrite recovers frame slots the register model lost track of, but LLVM's
// own escape analysis only sees the IR: when the pointer that reads the frame
// was rebuilt as an unknown clobber, the frame looks store-only and InstCombine
// removes it together with the callback addresses stored into it.  Passing the
// frame to a notdec.register.* intrinsic marks the object address-taken for the
// rest of the pipeline; the register model treats notdec.register.* calls as
// register-neutral, so the marker itself adds no register effect.
void attachNativeFrameKeepAlive(llvm::Function &function,
                                llvm::AllocaInst &storage) {
  constexpr llvm::StringLiteral keepName = NativeFrameKeepIntrinsicName;
  llvm::Module *module = storage.getModule();
  if (module == nullptr || !functionCanObserveFrame(function)) {
    return;
  }
  llvm::LLVMContext &context = module->getContext();
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *keepType = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                           {pointerType}, /*isVarArg=*/false);
  for (llvm::User *user : storage.users()) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(user);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == keepName) {
      return;
    }
  }
  llvm::Function *keep = module->getFunction(keepName);
  if (keep == nullptr) {
    keep = llvm::Function::Create(keepType, llvm::GlobalValue::ExternalLinkage,
                                  keepName, module);
  } else if (keep->getFunctionType() != keepType) {
    return;
  }
  llvm::IRBuilder<> builder(storage.getParent(),
                            std::next(storage.getIterator()));
  builder.CreateCall(keep, {&storage});
}

llvm::AllocaInst *stackAllocaBase(llvm::Value *value);

struct AlignedStackBaseInfo {
  uint64_t Alignment = 0;
  int64_t PreAlignOffset = 0;
};

struct AlignedStackFrameAddressValue {
  llvm::Instruction *Instruction = nullptr;
  int64_t Offset = 0;
  llvm::Value *Base = nullptr;
};

std::optional<AlignedStackBaseInfo>
alignedStackBaseInfo(llvm::Value *base,
                     const NativeStackAddressAnalysis &addresses) {
  if (base == nullptr) {
    return std::nullopt;
  }
  auto *binary =
      llvm::dyn_cast<llvm::BinaryOperator>(base->stripPointerCasts());
  if (binary == nullptr || binary->getOpcode() != llvm::Instruction::And) {
    return std::nullopt;
  }
  for (unsigned maskOperand = 0; maskOperand < 2; ++maskOperand) {
    llvm::Value *maskValue = binary->getOperand(maskOperand);
    llvm::Value *stackOperand = binary->getOperand(1 - maskOperand);
    auto *constant = llvm::dyn_cast<llvm::ConstantInt>(maskValue);
    if (constant == nullptr || constant->getBitWidth() > 64) {
      continue;
    }
    int64_t mask = constant->getSExtValue();
    if (mask >= -1) {
      continue;
    }
    uint64_t magnitude = 0 - static_cast<uint64_t>(mask);
    if (!llvm::isPowerOf2_64(magnitude)) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForIntegerValue(stackOperand);
    if (address && address->Kind == NativeStackAddressKind::EntryStackPointer &&
        address->Offset <= 0) {
      return AlignedStackBaseInfo{magnitude, address->Offset};
    }
  }
  return std::nullopt;
}

bool valueFeedsAlignedStackInput(llvm::Value &value,
                                  const NativeStackAddressAnalysis &addresses,
                                  llvm::Value *alignedBase,
                                  std::set<llvm::Value *> &seen) {
  if (!seen.insert(&value).second) {
    return false;
  }
  for (llvm::User *user : value.users()) {
    auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
    if (instruction == nullptr) {
      continue;
    }
    std::optional<NativeStackAddress> address;
    if (llvm::isa<llvm::IntToPtrInst>(instruction)) {
      address = addresses.addressForPointer(instruction);
    } else if (instruction->getType()->isIntegerTy()) {
      address = addresses.addressForIntegerValue(instruction);
    }
    if (address && address->Kind == NativeStackAddressKind::RelativeStackPointer &&
        address->Base == alignedBase && address->Offset >= 0) {
      return true;
    }
    if (llvm::isa<llvm::BinaryOperator>(instruction) ||
        llvm::isa<llvm::CastInst>(instruction) ||
        llvm::isa<llvm::PHINode>(instruction) ||
        llvm::isa<llvm::SelectInst>(instruction)) {
      if (valueFeedsAlignedStackInput(*instruction, addresses, alignedBase,
                                      seen)) {
        return true;
      }
    }
  }
  return false;
}

bool isDerivedFromNativeFrame(llvm::Value *value,
                              llvm::AllocaInst &storage,
                              std::set<llvm::Value *> &visiting,
                              std::set<llvm::Value *> &assumed);

// Stores to one exact slot GEP that may reach `load` without an intervening
// store to the same slot.  A spill slot can be reused for unrelated values at
// other program points; only the reaching stores can define this load.
std::vector<llvm::StoreInst *>
reachingStoresToSlotLoad(llvm::LoadInst *load, llvm::GetElementPtrInst *slot) {
  std::set<llvm::StoreInst *> found;
  struct WorkItem {
    llvm::BasicBlock *Block = nullptr;
    llvm::Instruction *From = nullptr; // nullptr: scan the whole block
  };
  std::vector<WorkItem> worklist;
  std::map<llvm::BasicBlock *, int> scanned; // 1: prefix, 2: whole block
  worklist.push_back({load->getParent(), load});
  while (!worklist.empty()) {
    WorkItem item = worklist.back();
    worklist.pop_back();
    llvm::BasicBlock *block = item.Block;
    if (block == nullptr) {
      continue;
    }
    int needed = item.From == nullptr ? 2 : 1;
    if (scanned[block] >= needed) {
      continue;
    }
    scanned[block] = needed;
    bool killed = false;
    // A load at the block head has no preceding instruction in this block
    // (std::prev(begin()) would wrap to the end() sentinel), and an empty
    // block has no last instruction either; skip the scan and fall through
    // to predecessor traversal in both cases.
    bool skipScan = (item.From == nullptr && block->empty()) ||
                    (item.From != nullptr &&
                     item.From->getIterator() == block->begin());
    if (!skipScan) {
      auto it = item.From == nullptr ? std::prev(block->end())
                                     : std::prev(item.From->getIterator());
      while (true) {
        llvm::Instruction &inst = *it;
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
            store != nullptr &&
            store->getPointerOperand()->stripPointerCasts() == slot) {
          found.insert(store);
          killed = true;
          break;
        }
        if (it == block->begin()) {
          break;
        }
        --it;
      }
    }
    if (killed) {
      continue;
    }
    for (llvm::BasicBlock *pred : llvm::predecessors(block)) {
      worklist.push_back({pred, nullptr});
    }
  }
  return {found.begin(), found.end()};
}

bool derivedFromStorageSlotLoad(llvm::LoadInst *load,
                                llvm::AllocaInst &storage,
                                std::set<llvm::Value *> &visiting,
                                std::set<llvm::Value *> &assumed) {
  llvm::Value *pointer = load->getPointerOperand()->stripPointerCasts();
  if (stackAllocaBase(pointer) != &storage) {
    return false;
  }
  auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer);
  std::vector<llvm::StoreInst *> stores;
  if (gep != nullptr) {
    for (llvm::User *user : gep->users()) {
      if (auto *otherLoad = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (otherLoad->getPointerOperand()->stripPointerCasts() != gep) {
          return false;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand()->stripPointerCasts() != gep) {
          return false;
        }
        continue;
      }
      return false;
    }
    stores = reachingStoresToSlotLoad(load, gep);
  } else if (pointer == &storage) {
    for (llvm::User *user : storage.users()) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand()->stripPointerCasts() == pointer) {
          stores.push_back(store);
        }
      }
    }
  } else {
    return false;
  }
  if (stores.empty()) {
    return false;
  }
  bool anyGround = false;
  for (llvm::StoreInst *store : stores) {
    assumed.erase(load);
    bool usedCycle = false;
    bool derived = isDerivedFromNativeFrame(store->getValueOperand(), storage,
                                            visiting, assumed);
    usedCycle = assumed.count(load) != 0;
    if (usedCycle) {
      assumed.erase(load);
    }
    if (!derived) {
      return false;
    }
    anyGround = anyGround || !usedCycle;
  }
  return anyGround;
}

bool isDerivedFromNativeFrame(llvm::Value *value,
                              llvm::AllocaInst &storage,
                              std::set<llvm::Value *> &visiting,
                              std::set<llvm::Value *> &assumed) {
  if (value == nullptr) {
    return false;
  }
  value = value->stripPointerCasts();
  if (value == &storage || stackAllocaBase(value) == &storage) {
    return true;
  }
  if (visiting.count(value) != 0) {
    assumed.insert(value);
    return true;
  }
  visiting.insert(value);
  bool result = false;
  if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntInst>(value)) {
    result = isDerivedFromNativeFrame(ptrToInt->getPointerOperand(), storage,
                                      visiting, assumed);
  } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    result = derivedFromStorageSlotLoad(load, storage, visiting, assumed);
  } else if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    bool any = false;
    bool all = true;
    bool anyGround = false;
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (incoming == value) {
        continue;
      }
      any = true;
      assumed.erase(value);
      bool derived =
          isDerivedFromNativeFrame(incoming, storage, visiting, assumed);
      bool usedCycle = assumed.count(value) != 0;
      if (usedCycle) {
        assumed.erase(value);
      }
      if (!derived) {
        all = false;
      } else {
        anyGround = anyGround || !usedCycle;
      }
    }
    result = any && all && anyGround;
  } else if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    if (binary->getOpcode() == llvm::Instruction::Add) {
      if (llvm::isa<llvm::ConstantInt>(binary->getOperand(1)) &&
          isDerivedFromNativeFrame(binary->getOperand(0), storage, visiting,
                                   assumed)) {
        result = true;
      } else if (llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) &&
                 isDerivedFromNativeFrame(binary->getOperand(1), storage,
                                          visiting, assumed)) {
        result = true;
      }
    } else if (binary->getOpcode() == llvm::Instruction::Sub) {
      result =
          llvm::isa<llvm::ConstantInt>(binary->getOperand(1)) &&
          isDerivedFromNativeFrame(binary->getOperand(0), storage, visiting,
                                   assumed);
    }
  }
  visiting.erase(value);
  assumed.erase(value);
  return result;
}

bool isDerivedFromNativeFrame(llvm::Value *value,
                              llvm::AllocaInst &storage) {
  std::set<llvm::Value *> visiting;
  std::set<llvm::Value *> assumed;
  return isDerivedFromNativeFrame(value, storage, visiting, assumed);
}

bool isFrameRelativeSentinel(llvm::Instruction &instruction,
                             llvm::AllocaInst &storage) {
  std::set<llvm::Value *> family;
  std::vector<llvm::Value *> worklist;
  family.insert(&instruction);
  worklist.push_back(&instruction);
  auto addValue = [&](llvm::Value *value) {
    if (value != nullptr && family.insert(value).second) {
      worklist.push_back(value);
    }
  };
  while (!worklist.empty()) {
    llvm::Value *value = worklist.back();
    worklist.pop_back();
    for (llvm::User *user : value->users()) {
      auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
      if (userInst == nullptr) {
        continue;
      }
      if (llvm::isa<llvm::PHINode>(userInst)) {
        addValue(userInst);
        continue;
      }
      if (auto *select = llvm::dyn_cast<llvm::SelectInst>(userInst)) {
        if (select->getCondition() != value) {
          addValue(userInst);
        }
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(userInst)) {
        if (binary->getOpcode() == llvm::Instruction::Add) {
          llvm::Value *other = binary->getOperand(0) == value
                                   ? binary->getOperand(1)
                                   : binary->getOperand(0);
          if (llvm::isa<llvm::ConstantInt>(other)) {
            addValue(userInst);
          }
        } else if (binary->getOpcode() == llvm::Instruction::Sub &&
                   binary->getOperand(0) == value &&
                   llvm::isa<llvm::ConstantInt>(binary->getOperand(1))) {
          addValue(userInst);
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(userInst)) {
        if (store->getValueOperand() != value) {
          continue;
        }
        auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
            store->getPointerOperand()->stripPointerCasts());
        if (gep == nullptr || stackAllocaBase(gep) != &storage) {
          continue;
        }
        for (llvm::User *gepUser : gep->users()) {
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(gepUser)) {
            if (load->getPointerOperand()->stripPointerCasts() == gep) {
              addValue(load);
            }
          }
        }
      }
    }
  }
  bool foundTerminal = false;
  for (llvm::Value *value : family) {
    for (llvm::User *user : value->users()) {
      auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
      if (userInst == nullptr) {
        return false;
      }
      if (llvm::isa<llvm::ICmpInst>(userInst)) {
        auto *icmp = llvm::cast<llvm::ICmpInst>(userInst);
        llvm::Value *other = icmp->getOperand(0) == value
                                 ? icmp->getOperand(1)
                                 : icmp->getOperand(0);
        if (!isDerivedFromNativeFrame(other, storage)) {
          return false;
        }
        foundTerminal = true;
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(userInst)) {
        llvm::Value *other = binary->getOperand(0) == value
                                 ? binary->getOperand(1)
                                 : binary->getOperand(0);
        if (binary->getOpcode() == llvm::Instruction::Sub) {
          if (llvm::isa<llvm::ConstantInt>(other)) {
            if (binary->getOperand(0) != value) {
              return false;
            }
            continue;
          }
          if (!isDerivedFromNativeFrame(other, storage)) {
            return false;
          }
          foundTerminal = true;
          continue;
        }
        if (binary->getOpcode() == llvm::Instruction::Add &&
            llvm::isa<llvm::ConstantInt>(other)) {
          continue;
        }
        return false;
      }
      if (llvm::isa<llvm::PHINode>(userInst)) {
        continue;
      }
      if (auto *select = llvm::dyn_cast<llvm::SelectInst>(userInst)) {
        if (select->getCondition() == value) {
          return false;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(userInst)) {
        if (store->getValueOperand() != value) {
          return false;
        }
        auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
            store->getPointerOperand()->stripPointerCasts());
        if (gep == nullptr || stackAllocaBase(gep) != &storage) {
          return false;
        }
        for (llvm::User *gepUser : gep->users()) {
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(gepUser)) {
            if (load->getPointerOperand()->stripPointerCasts() == gep) {
              continue;
            }
            return false;
          }
          if (auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(gepUser)) {
            if (otherStore->getPointerOperand()->stripPointerCasts() != gep) {
              return false;
            }
            if (family.count(otherStore->getValueOperand()) == 0) {
              return false;
            }
            continue;
          }
          return false;
        }
        continue;
      }
      return false;
    }
  }
  return foundTerminal;
}

// ===== GCC -fstack-clash-protection 动态 alloca 改写 =====
//
// 识别两种编译器生成的栈探测模式并改写为 LLVM alloca，使后续栈帧改写
// 不再把探测用的 @RSP 读写当成入口栈指针残留：
//   模式 1：单块常量局部 alloca（sub rsp, C 后 probe 读 + 对齐计算）；
//   模式 2：4KB stack-probe 循环动态 alloca（Header/Loop/Tail/Done 四块）。
// 函数级护栏保证 @RBP 是帧基址（entry 设帧基址且有尾声恢复 @RSP），
// 任一模式匹配不上就原样保留，保守跳过。
static bool isFlagRegisterGlobal(llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return false;
  }
  std::string name = registerName(*global);
  return name == "CF" || name == "OF" || name == "SF" || name == "ZF" ||
         name == "PF" || name == "AF" || name == "DF" || name == "NG" ||
         name == "ZR" || name == "CY" || name == "OV" ||
         name == "shift_carry" || name == "tmpCY" || name == "tmpOV" ||
         name == "tmpNG" || name == "tmpZR";
}

static bool dynStackConstInt64(llvm::Value *value, int64_t &out) {
  auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
  if (constant == nullptr || constant->getBitWidth() > 64) {
    return false;
  }
  out = constant->getSExtValue();
  return true;
}

static bool dynStackIsPow2(uint64_t value) {
  return value != 0 && (value & (value - 1)) == 0;
}

static llvm::GlobalVariable *dynStackGlobalFromPointer(llvm::Value *pointer) {
  if (pointer == nullptr) {
    return nullptr;
  }
  return llvm::dyn_cast<llvm::GlobalVariable>(pointer->stripPointerCasts());
}

static bool dynStackIsLoadFrom(llvm::Value *value,
                               llvm::GlobalVariable *global) {
  auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
  return load != nullptr && dynStackGlobalFromPointer(
                                 load->getPointerOperand()) == global;
}

static bool dynStackStoreTo(llvm::StoreInst *store,
                            llvm::GlobalVariable *global) {
  return store != nullptr &&
         dynStackGlobalFromPointer(store->getPointerOperand()) == global;
}

static bool dynStackAddLoadConst(llvm::Value *value,
                                 llvm::GlobalVariable *global,
                                 int64_t &constantOut,
  llvm::LoadInst **loadOut = nullptr) {
  auto *add = llvm::dyn_cast_or_null<llvm::BinaryOperator>(value);
  if (add == nullptr || add->getOpcode() != llvm::Instruction::Add) {
    return false;
  }
  for (int index = 0; index < 2; ++index) {
    llvm::Value *loaded = add->getOperand(index);
    llvm::Value *constant = add->getOperand(1 - index);
    int64_t parsed = 0;
    if (dynStackIsLoadFrom(loaded, global) &&
        dynStackConstInt64(constant, parsed)) {
      constantOut = parsed;
      if (loadOut != nullptr) {
        *loadOut = llvm::cast<llvm::LoadInst>(loaded);
      }
      return true;
    }
  }
  return false;
}

static bool dynStackIsPureIntrinsicCall(llvm::CallBase *call) {
  llvm::Function *callee = call == nullptr ? nullptr : call->getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  llvm::StringRef name = callee->getName();
  return name.starts_with("llvm.ctpop") ||
         name.starts_with("llvm.ctlz") || name.starts_with("llvm.cttz") ||
         name.starts_with("llvm.sadd.with.overflow") ||
         name.starts_with("llvm.uadd.with.overflow") ||
         name.starts_with("llvm.ssub.with.overflow") ||
         name.starts_with("llvm.usub.with.overflow") ||
         name.starts_with("notdec.partial_read") ||
         name.starts_with("notdec.unknown.");
}

static bool dynStackIsProbeWritebackStore(llvm::StoreInst *store) {
  if (store == nullptr) {
    return false;
  }
  auto *pointer = llvm::dyn_cast<llvm::IntToPtrInst>(
      store->getPointerOperand()->stripPointerCasts());
  if (pointer == nullptr) {
    return false;
  }
  llvm::Value *value = store->getValueOperand();
  auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
  if (load != nullptr && load->getPointerOperand() == pointer) {
    return true;
  }
  auto *orOp = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (orOp == nullptr || orOp->getOpcode() != llvm::Instruction::Or) {
    return false;
  }
  for (int index = 0; index < 2; ++index) {
    int64_t parsed = 0;
    auto *candidate = llvm::dyn_cast<llvm::LoadInst>(orOp->getOperand(index));
    if (candidate != nullptr &&
        candidate->getPointerOperand() == pointer &&
        dynStackConstInt64(orOp->getOperand(1 - index), parsed) &&
        parsed == 0) {
      return true;
    }
  }
  return false;
}

struct DynStackFlagsContext {
  llvm::Value *ProbeLoad = nullptr;
  llvm::Value *ProbeOr = nullptr;
  llvm::Value *ProbePtr = nullptr;
  llvm::SmallPtrSet<llvm::Value *, 16> Visiting;
};

static bool dynStackValueOnlyFlagsOrDead(llvm::Value *value,
                                         DynStackFlagsContext &context);

static bool dynStackUserOnlyFlagsOrDead(llvm::Value *root, llvm::User *user,
                                        DynStackFlagsContext &context) {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(user);
  if (instruction == nullptr) {
    return false;
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(instruction)) {
    if (store->getValueOperand() != root) {
      return false;
    }
    if (isFlagRegisterGlobal(
            dynStackGlobalFromPointer(store->getPointerOperand()))) {
      return true;
    }
    return (root == context.ProbeLoad || root == context.ProbeOr) &&
           store->getPointerOperand() == context.ProbePtr;
  }
  if (llvm::isa<llvm::BinaryOperator>(instruction) ||
      llvm::isa<llvm::ICmpInst>(instruction) ||
      llvm::isa<llvm::CastInst>(instruction) ||
      llvm::isa<llvm::SelectInst>(instruction) ||
      llvm::isa<llvm::ExtractValueInst>(instruction)) {
    return dynStackValueOnlyFlagsOrDead(instruction, context);
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(instruction)) {
    return dynStackIsPureIntrinsicCall(call) &&
           dynStackValueOnlyFlagsOrDead(instruction, context);
  }
  return false;
}

static bool dynStackValueOnlyFlagsOrDead(llvm::Value *value,
                                         DynStackFlagsContext &context) {
  if (value == nullptr) {
    return false;
  }
  if (!context.Visiting.insert(value).second) {
    return false;
  }
  bool ok = true;
  for (llvm::User *user : value->users()) {
    if (!dynStackUserOnlyFlagsOrDead(value, user, context)) {
      ok = false;
      break;
    }
  }
  context.Visiting.erase(value);
  return ok;
}

static bool dynStackIsBefore(llvm::Instruction *first,
                             llvm::Instruction *second) {
  if (first == nullptr || second == nullptr ||
      first->getParent() != second->getParent()) {
    return false;
  }
  for (llvm::Instruction &instruction : *first->getParent()) {
    if (&instruction == first) {
      return true;
    }
    if (&instruction == second) {
      return false;
    }
  }
  return false;
}

struct DynStackAlignedInfo {
  llvm::BinaryOperator *Aligned = nullptr;
  llvm::BinaryOperator *Plus = nullptr;
  llvm::LoadInst *RspLoad = nullptr;
  llvm::LoadInst *IntermediateLoad = nullptr;
  llvm::StoreInst *IntermediateStore = nullptr;
  llvm::StoreInst *AlignedStore = nullptr;
  llvm::GlobalVariable *IntermediateReg = nullptr;
  uint64_t Alignment = 0;
};

static bool dynStackParseAligned(llvm::Value *candidate,
                                 llvm::GlobalVariable *stackPointer,
                                 DynStackAlignedInfo &info) {
  auto *aligned = llvm::dyn_cast_or_null<llvm::BinaryOperator>(candidate);
  if (aligned == nullptr || aligned->getOpcode() != llvm::Instruction::And) {
    return false;
  }
  llvm::Value *maskValue = nullptr;
  llvm::Value *plusCandidate = nullptr;
  int64_t mask = 0;
  for (int index = 0; index < 2; ++index) {
    int64_t parsed = 0;
    if (dynStackConstInt64(aligned->getOperand(index), parsed) &&
        parsed < 0 &&
        parsed != std::numeric_limits<int64_t>::min()) {
      mask = parsed;
      maskValue = aligned->getOperand(index);
      plusCandidate = aligned->getOperand(1 - index);
      break;
    }
  }
  if (maskValue == nullptr) {
    return false;
  }
  uint64_t alignment = static_cast<uint64_t>(-mask);
  if (!dynStackIsPow2(alignment) || alignment < 8) {
    return false;
  }
  llvm::LoadInst *rspLoad = nullptr;
  auto *plus = llvm::dyn_cast_or_null<llvm::BinaryOperator>(plusCandidate);
  int64_t plusConstant = 0;
  if (plus != nullptr && dynStackAddLoadConst(plus, stackPointer, plusConstant,
                                              &rspLoad) &&
      plusConstant == static_cast<int64_t>(alignment - 1)) {
    info.Plus = plus;
    info.RspLoad = rspLoad;
  } else if (auto *load =
                 llvm::dyn_cast_or_null<llvm::LoadInst>(plusCandidate)) {
    llvm::GlobalVariable *reg =
        dynStackGlobalFromPointer(load->getPointerOperand());
    if (reg == nullptr || reg == stackPointer || isFlagRegisterGlobal(reg)) {
      return false;
    }
    llvm::BinaryOperator *foundPlus = nullptr;
    llvm::LoadInst *foundRspLoad = nullptr;
    for (llvm::Instruction &instruction : *load->getParent()) {
      if (&instruction == load) {
        break;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (!dynStackStoreTo(store, reg)) {
        continue;
      }
      auto *candidatePlus =
          llvm::dyn_cast<llvm::BinaryOperator>(store->getValueOperand());
      llvm::LoadInst *candidateLoad = nullptr;
      int64_t candidateConstant = 0;
      if (candidatePlus != nullptr &&
          dynStackAddLoadConst(candidatePlus, stackPointer, candidateConstant,
                               &candidateLoad) &&
          candidateConstant == static_cast<int64_t>(alignment - 1)) {
        foundPlus = candidatePlus;
        foundRspLoad = candidateLoad;
      }
    }
    if (foundPlus == nullptr) {
      return false;
    }
    info.Plus = foundPlus;
    info.RspLoad = foundRspLoad;
    info.IntermediateLoad = load;
    info.IntermediateReg = reg;
  } else {
    return false;
  }
  info.Aligned = aligned;
  info.Alignment = alignment;
  return true;
}

static bool dynStackResolveIntermediate(llvm::BasicBlock *block,
                                        DynStackAlignedInfo &info,
                                        llvm::GlobalVariable *stackPointer) {
  llvm::SmallVector<llvm::StoreInst *, 4> plusStores;
  for (llvm::Instruction &instruction : *block) {
    if (&instruction == info.Aligned) {
      break;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (store != nullptr && store->getValueOperand() == info.Plus) {
      auto *reg = dynStackGlobalFromPointer(store->getPointerOperand());
      if (reg == nullptr || reg == stackPointer ||
          isFlagRegisterGlobal(reg)) {
        return false;
      }
      if (info.IntermediateLoad != nullptr && reg != info.IntermediateReg) {
        continue;
      }
      plusStores.push_back(store);
      info.IntermediateReg = reg;
    }
  }
  if (plusStores.empty()) {
    return info.IntermediateLoad == nullptr;
  }
  if (plusStores.size() != 1) {
    return false;
  }
  llvm::StoreInst *alignedStore = nullptr;
  bool seenAligned = false;
  for (llvm::Instruction &instruction : *block) {
    if (&instruction == info.Aligned) {
      seenAligned = true;
      continue;
    }
    if (!seenAligned) {
      continue;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (!dynStackStoreTo(store, info.IntermediateReg) ||
        store->getValueOperand() != info.Aligned) {
      continue;
    }
    alignedStore = store;
    break;
  }
  if (alignedStore == nullptr) {
    return false;
  }
  info.IntermediateStore = plusStores.front();
  info.AlignedStore = alignedStore;
  bool between = false;
  for (llvm::Instruction &instruction : *block) {
    if (&instruction == info.IntermediateStore) {
      between = true;
      continue;
    }
    if (&instruction == alignedStore) {
      break;
    }
    if (!between) {
      continue;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load != nullptr && load != info.IntermediateLoad &&
        dynStackGlobalFromPointer(load->getPointerOperand()) ==
            info.IntermediateReg) {
      return false;
    }
  }
  return true;
}

struct DynStackProbeInfo {
  llvm::LoadInst *BaseLoad = nullptr;
  llvm::BinaryOperator *AddrAdd = nullptr;
  llvm::IntToPtrInst *Ptr = nullptr;
  llvm::LoadInst *Load = nullptr;
  llvm::BinaryOperator *Or = nullptr;
  llvm::StoreInst *Writeback = nullptr;
};

static void dynStackFindProbes(llvm::BasicBlock *block,
                               llvm::GlobalVariable *stackPointer,
                               int64_t size,
                               llvm::SmallVector<DynStackProbeInfo, 4> &out) {
  for (llvm::Instruction &instruction : *block) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr || !load->getType()->isIntegerTy(64)) {
      continue;
    }
    auto *pointer = llvm::dyn_cast<llvm::IntToPtrInst>(
        load->getPointerOperand()->stripPointerCasts());
    if (pointer == nullptr) {
      continue;
    }
    auto *addrAdd =
        llvm::dyn_cast<llvm::BinaryOperator>(pointer->getOperand(0));
    if (addrAdd == nullptr ||
        addrAdd->getOpcode() != llvm::Instruction::Add) {
      continue;
    }
    llvm::LoadInst *baseLoad = nullptr;
    int64_t offset = 0;
    bool matched = false;
    for (int index = 0; index < 2; ++index) {
      int64_t parsed = 0;
      if (dynStackIsLoadFrom(addrAdd->getOperand(index), stackPointer) &&
          dynStackConstInt64(addrAdd->getOperand(1 - index), parsed) &&
          parsed == size - 8) {
        baseLoad = llvm::cast<llvm::LoadInst>(addrAdd->getOperand(index));
        offset = parsed;
        matched = offset == size - 8;
        break;
      }
    }
    if (!matched) {
      continue;
    }
    DynStackProbeInfo probe;
    probe.BaseLoad = baseLoad;
    probe.AddrAdd = addrAdd;
    probe.Ptr = pointer;
    probe.Load = load;
    for (llvm::User *user : load->users()) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
      if (store != nullptr && store->getValueOperand() == load &&
          store->getPointerOperand() == pointer) {
        probe.Writeback = store;
        continue;
      }
      auto *orOp = llvm::dyn_cast<llvm::BinaryOperator>(user);
      int64_t parsed = 0;
      if (orOp != nullptr && orOp->getOpcode() == llvm::Instruction::Or &&
          ((orOp->getOperand(0) == load &&
            dynStackConstInt64(orOp->getOperand(1), parsed) &&
            parsed == 0) ||
           (orOp->getOperand(1) == load &&
            dynStackConstInt64(orOp->getOperand(0), parsed) &&
            parsed == 0))) {
        probe.Or = orOp;
        for (llvm::User *orUser : orOp->users()) {
          auto *writeback = llvm::dyn_cast<llvm::StoreInst>(orUser);
          if (writeback != nullptr &&
              writeback->getValueOperand() == orOp &&
              writeback->getPointerOperand() == pointer) {
            probe.Writeback = writeback;
          }
        }
      }
    }
    out.push_back(probe);
  }
}

static bool dynStackValidateProbe(
    const DynStackProbeInfo &probe,
    llvm::ArrayRef<llvm::Value *> allowedPtrs) {
  // Real O3 IR may share one AddrAdd (`add %RSP, 24`) across several
  // inttoptr/load probes (e.g. `orq $0, 24(%rsp)` expanded for SF/ZF/PF).
  // Accept any user that is one of the candidate probes' Ptrs; the caller
  // guarantees every such probe is rewritten together (or the whole
  // rewrite is skipped via hasUnvalidatedProbe).
  for (llvm::User *user : probe.AddrAdd->users()) {
    bool allowed = false;
    for (llvm::Value *allowedPtr : allowedPtrs) {
      allowed |= user == allowedPtr;
    }
    if (!allowed) {
      return false;
    }
  }
  for (llvm::User *user : probe.Ptr->users()) {
    if (user != probe.Load && user != probe.Writeback) {
      return false;
    }
  }
  DynStackFlagsContext context;
  context.ProbeLoad = probe.Load;
  context.ProbeOr = probe.Or;
  context.ProbePtr = probe.Ptr;
  return dynStackValueOnlyFlagsOrDead(probe.Load, context);
}

static bool dynStackRewriteMode1Block(llvm::BasicBlock *block,
                                      llvm::GlobalVariable *stackPointer) {
  llvm::SmallVector<llvm::Instruction *, 32> instructions;
  for (llvm::Instruction &instruction : *block) {
    instructions.push_back(&instruction);
  }
  for (llvm::Instruction *candidateRaw : instructions) {
    auto *candidateStore = llvm::dyn_cast<llvm::StoreInst>(candidateRaw);
    if (!dynStackStoreTo(candidateStore, stackPointer)) {
      continue;
    }
    llvm::LoadInst *beforeLoad = nullptr;
    int64_t negativeSize = 0;
    if (!dynStackAddLoadConst(candidateStore->getValueOperand(), stackPointer,
                              negativeSize, &beforeLoad) ||
        beforeLoad->getParent() != block ||
        !dynStackIsBefore(beforeLoad, candidateStore)) {
      continue;
    }
    int64_t size = -negativeSize;
    if (size < 16 || size > 4096 || size % 16 != 0) {
      continue;
    }
    bool hasLaterRspStore = false;
    for (llvm::Instruction *instruction : instructions) {
      if (instruction == candidateStore ||
          !dynStackIsBefore(candidateStore, instruction)) {
        continue;
      }
      if (dynStackStoreTo(llvm::dyn_cast<llvm::StoreInst>(instruction),
                          stackPointer)) {
        hasLaterRspStore = true;
        break;
      }
    }
    if (hasLaterRspStore) {
      continue;
    }
    llvm::Value *newRsp = candidateStore->getValueOperand();
    for (llvm::Instruction *alignedRaw : instructions) {
      if (!dynStackIsBefore(candidateStore, alignedRaw)) {
        continue;
      }
      DynStackAlignedInfo info;
      if (!dynStackParseAligned(alignedRaw, stackPointer, info) ||
          info.Alignment > static_cast<uint64_t>(size) ||
          info.RspLoad->getParent() != block ||
          !dynStackIsBefore(candidateStore, info.RspLoad) ||
          !dynStackIsBefore(info.RspLoad, info.Plus) ||
          !dynStackResolveIntermediate(block, info, stackPointer)) {
        continue;
      }
      llvm::SmallVector<DynStackProbeInfo, 4> allProbes;
      dynStackFindProbes(block, stackPointer, size, allProbes);
      llvm::SmallVector<DynStackProbeInfo, 4> probes;
      llvm::SmallVector<llvm::Value *, 4> allowedProbePtrs;
      for (const DynStackProbeInfo &probe : allProbes) {
        if (probe.BaseLoad->getParent() == block &&
            dynStackIsBefore(candidateStore, probe.BaseLoad)) {
          allowedProbePtrs.push_back(probe.Ptr);
        }
      }
      for (const DynStackProbeInfo &probe : allProbes) {
        if (probe.BaseLoad->getParent() == block &&
            dynStackIsBefore(candidateStore, probe.BaseLoad) &&
            dynStackValidateProbe(probe, allowedProbePtrs)) {
          probes.push_back(probe);
        }
      }
      bool hasUnvalidatedProbe = false;
      for (const DynStackProbeInfo &probe : allProbes) {
        if (probe.BaseLoad->getParent() == block &&
            dynStackIsBefore(candidateStore, probe.BaseLoad)) {
          bool kept = false;
          for (const DynStackProbeInfo &keptProbe : probes) {
            kept |= keptProbe.Load == probe.Load;
          }
          hasUnvalidatedProbe |= !kept;
        }
      }
      if (hasUnvalidatedProbe) {
        continue;
      }
      bool ok = true;
      {
        DynStackFlagsContext context;
        for (llvm::User *user : newRsp->users()) {
          if (user == candidateStore) {
            continue;
          }
          if (!dynStackUserOnlyFlagsOrDead(newRsp, user, context)) {
            ok = false;
            break;
          }
        }
      }
      if (!ok) {
        continue;
      }
      {
        DynStackFlagsContext context;
        for (llvm::User *user : info.Plus->users()) {
          if (user == info.Aligned || user == info.IntermediateStore) {
            continue;
          }
          if (!dynStackUserOnlyFlagsOrDead(info.Plus, user, context)) {
            ok = false;
            break;
          }
        }
      }
      if (!ok) {
        continue;
      }
      for (llvm::Instruction *instruction : instructions) {
        if (!dynStackIsBefore(candidateStore, instruction)) {
          continue;
        }
        auto *rspLoad = llvm::dyn_cast<llvm::LoadInst>(instruction);
        if (rspLoad == nullptr ||
            dynStackGlobalFromPointer(rspLoad->getPointerOperand()) !=
                stackPointer) {
          continue;
        }
        DynStackFlagsContext context;
        for (llvm::User *user : rspLoad->users()) {
          if (rspLoad == info.RspLoad && user == info.Plus) {
            continue;
          }
          bool isProbeAddr = false;
          for (const DynStackProbeInfo &probe : probes) {
            isProbeAddr |= user == probe.AddrAdd;
          }
          if (isProbeAddr) {
            continue;
          }
          if (!dynStackUserOnlyFlagsOrDead(rspLoad, user, context)) {
            ok = false;
            break;
          }
        }
        if (!ok) {
          break;
        }
      }
      if (!ok) {
        continue;
      }
      llvm::IRBuilder<> builder(block, info.Aligned->getIterator());
      auto *dynAlloca = builder.CreateAlloca(
          llvm::ArrayType::get(llvm::Type::getInt8Ty(block->getContext()),
                               static_cast<uint64_t>(size)),
          nullptr, "notdec_stack.dyn_alloca");
      dynAlloca->setAlignment(llvm::Align(info.Alignment));
      llvm::Value *dynInt = builder.CreatePtrToInt(
          dynAlloca, llvm::Type::getInt64Ty(block->getContext()),
          "notdec_stack.dyn_alloca.int");
      info.Aligned->replaceAllUsesWith(dynInt);
      if (info.IntermediateStore != nullptr) {
        info.IntermediateStore->eraseFromParent();
      }
      for (const DynStackProbeInfo &probe : probes) {
        if (probe.Writeback != nullptr) {
          probe.Writeback->eraseFromParent();
        }
        probe.Load->replaceAllUsesWith(
            llvm::ConstantInt::get(llvm::Type::getInt64Ty(block->getContext()),
                                   0));
      }
      candidateStore->eraseFromParent();
      llvm::RecursivelyDeleteTriviallyDeadInstructions(info.Aligned);
      // Probe Load uses were already replaced with 0 above (and Writebacks
      // erased), so delete in Load -> Ptr -> AddrAdd order. A shared
      // AddrAdd is erased only once its last probe Ptr is gone
      // (use_empty), so later probes never dereference a freed AddrAdd.
      for (const DynStackProbeInfo &probe : probes) {
        if (probe.Load->getParent() != nullptr) {
          probe.Load->eraseFromParent();
        }
        if (probe.Ptr->getParent() != nullptr && probe.Ptr->use_empty()) {
          probe.Ptr->eraseFromParent();
        }
        if (probe.AddrAdd->getParent() != nullptr &&
            probe.AddrAdd->use_empty()) {
          probe.AddrAdd->eraseFromParent();
        }
      }
      return true;
    }
  }
  return false;
}

static bool dynStackBlockSetEquals(llvm::BasicBlock *block,
                                   llvm::SmallPtrSetImpl<llvm::BasicBlock *> &set,
                                   bool predecessors) {
  llvm::SmallPtrSet<llvm::BasicBlock *, 8> actual;
  if (predecessors) {
    for (llvm::BasicBlock *pred : llvm::predecessors(block)) {
      actual.insert(pred);
    }
  } else {
    for (llvm::BasicBlock *succ : llvm::successors(block)) {
      actual.insert(succ);
    }
  }
  return actual == set;
}

static bool dynStackCondBrEqualTo(llvm::BranchInst *branch,
                                  llvm::BasicBlock *equalTarget,
                                  llvm::BasicBlock *otherTarget,
                                  llvm::ICmpInst **cmpOut = nullptr) {
  if (branch == nullptr || !branch->isConditional()) {
    return false;
  }
  auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
  if (cmp == nullptr) {
    return false;
  }
  if (cmpOut != nullptr) {
    *cmpOut = cmp;
  }
  if (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) {
    return branch->getSuccessor(0) == equalTarget &&
           branch->getSuccessor(1) == otherTarget;
  }
  if (cmp->getPredicate() == llvm::ICmpInst::ICMP_NE) {
    return branch->getSuccessor(0) == otherTarget &&
           branch->getSuccessor(1) == equalTarget;
  }
  return false;
}

static bool dynStackBlockSideEffectsOk(
    llvm::BasicBlock *block, llvm::GlobalVariable *stackPointer,
    llvm::GlobalVariable *allowedReg, bool allowStackPointerStores,
    bool allowAllowedRegStores) {
  for (llvm::Instruction &instruction : *block) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      llvm::GlobalVariable *global =
          dynStackGlobalFromPointer(store->getPointerOperand());
      if (global == stackPointer) {
        if (!allowStackPointerStores) {
          return false;
        }
        continue;
      }
      if (global != nullptr && isFlagRegisterGlobal(global)) {
        continue;
      }
      if (allowedReg != nullptr && global == allowedReg) {
        if (!allowAllowedRegStores) {
          return false;
        }
        continue;
      }
      if (dynStackIsProbeWritebackStore(store)) {
        continue;
      }
      return false;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      // `and $0xfff, %edx` lifted to a partial_write of a flag register or
      // of the block's allowed remainder register is an allowed side
      // effect, mirroring the StoreInst handling above.
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr &&
          callee->getName().starts_with("notdec.partial_write") &&
          call->arg_size() >= 1) {
        llvm::GlobalVariable *global =
            dynStackGlobalFromPointer(call->getArgOperand(0));
        if ((global != nullptr && isFlagRegisterGlobal(global)) ||
            (allowAllowedRegStores && allowedReg != nullptr &&
             global == allowedReg)) {
          continue;
        }
      }
      if (!dynStackIsPureIntrinsicCall(call)) {
        return false;
      }
      continue;
    }
    if (llvm::isa<llvm::AtomicRMWInst>(instruction) ||
        llvm::isa<llvm::AtomicCmpXchgInst>(instruction) ||
        llvm::isa<llvm::VAArgInst>(instruction)) {
      return false;
    }
  }
  return true;
}

static bool dynStackRewriteProbeLoopOnce(llvm::Function *function,
                                         llvm::GlobalVariable *stackPointer) {
  llvm::SmallVector<llvm::BasicBlock *, 16> blocks;
  for (llvm::BasicBlock &block : *function) {
    blocks.push_back(&block);
  }
  for (llvm::BasicBlock *loopBB : blocks) {
    llvm::SmallPtrSet<llvm::BasicBlock *, 8> loopPreds;
    llvm::BasicBlock *headerBB = nullptr;
    for (llvm::BasicBlock *pred : llvm::predecessors(loopBB)) {
      loopPreds.insert(pred);
      if (pred != loopBB) {
        headerBB = pred;
      }
    }
    if (headerBB == nullptr || loopPreds.size() != 2 ||
        !loopPreds.count(loopBB)) {
      continue;
    }
    auto *loopBranch =
        llvm::dyn_cast_or_null<llvm::BranchInst>(loopBB->getTerminator());
    if (!loopBranch || !loopBranch->isConditional()) {
      continue;
    }
    llvm::BasicBlock *tailBB = nullptr;
    for (unsigned index = 0; index < loopBranch->getNumSuccessors(); ++index) {
      if (loopBranch->getSuccessor(index) != loopBB) {
        tailBB = loopBranch->getSuccessor(index);
      }
    }
    if (tailBB == nullptr ||
        !dynStackCondBrEqualTo(loopBranch, tailBB, loopBB)) {
      continue;
    }
    {
      llvm::SmallPtrSet<llvm::BasicBlock *, 8> expectedSuccs;
      expectedSuccs.insert(tailBB);
      expectedSuccs.insert(loopBB);
      if (!dynStackBlockSetEquals(loopBB, expectedSuccs, false)) {
        continue;
      }
    }
    llvm::ICmpInst *loopCmp =
        llvm::dyn_cast<llvm::ICmpInst>(loopBranch->getCondition());
    if (loopCmp == nullptr) {
      continue;
    }
    llvm::GlobalVariable *targetReg = nullptr;
    bool loopCmpOk = false;
    for (int index = 0; index < 2; ++index) {
      llvm::Value *left = loopCmp->getOperand(index);
      llvm::Value *right = loopCmp->getOperand(1 - index);
      auto *rightLoad = llvm::dyn_cast<llvm::LoadInst>(right);
      auto *global = rightLoad == nullptr
                         ? nullptr
                         : dynStackGlobalFromPointer(
                               rightLoad->getPointerOperand());
      if (dynStackIsLoadFrom(left, stackPointer) &&
          rightLoad != nullptr && rightLoad->getParent() == loopBB &&
          global != nullptr && global != stackPointer) {
        targetReg = global;
        loopCmpOk = true;
        break;
      }
    }
    if (!loopCmpOk) {
      continue;
    }
    unsigned rspStoreCount = 0;
    bool rspStorePatternOk = true;
    for (llvm::Instruction &instruction : *loopBB) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (!dynStackStoreTo(store, stackPointer)) {
        continue;
      }
      ++rspStoreCount;
      int64_t parsed = 0;
      rspStorePatternOk &= dynStackAddLoadConst(store->getValueOperand(),
                                                stackPointer, parsed) &&
                           parsed == -4096;
    }
    if (rspStoreCount != 1 || !rspStorePatternOk ||
        !dynStackBlockSideEffectsOk(loopBB, stackPointer, nullptr, true,
                                    false)) {
      continue;
    }
    auto *headerBranch =
        llvm::dyn_cast_or_null<llvm::BranchInst>(headerBB->getTerminator());
    llvm::ICmpInst *headerCmp = nullptr;
    if (!dynStackCondBrEqualTo(headerBranch, tailBB, loopBB, &headerCmp)) {
      continue;
    }
    llvm::LoadInst *rsp0 = nullptr;
    llvm::BinaryOperator *target = nullptr;
    llvm::Value *raw = nullptr;
    for (int index = 0; index < 2; ++index) {
      auto *candidateLoad =
          llvm::dyn_cast<llvm::LoadInst>(headerCmp->getOperand(index));
      auto *candidateTarget = llvm::dyn_cast<llvm::BinaryOperator>(
          headerCmp->getOperand(1 - index));
      if (candidateLoad == nullptr || candidateTarget == nullptr ||
          candidateTarget->getOpcode() != llvm::Instruction::Sub ||
          candidateTarget->getParent() != headerBB ||
          !dynStackIsLoadFrom(candidateLoad, stackPointer) ||
          candidateLoad->getParent() != headerBB) {
        continue;
      }
      // Real O3 IR may use two distinct loads of @RSP in headerBB: one for
      // `sub %rsp0, %pages` and another for `icmp eq %rsp1, %target`. Accept
      // distinct loads in either order as long as no store to @RSP lies
      // between them.
      auto *targetLoad = llvm::dyn_cast<llvm::LoadInst>(
          candidateTarget->getOperand(0));
      if (targetLoad == nullptr || targetLoad->getParent() != headerBB ||
          !dynStackIsLoadFrom(targetLoad, stackPointer)) {
        continue;
      }
      if (targetLoad != candidateLoad) {
        bool seenFirstLoad = false;
        bool rspStoreBetweenLoads = false;
        for (llvm::Instruction &instruction : *headerBB) {
          if (&instruction == candidateLoad ||
              &instruction == targetLoad) {
            if (seenFirstLoad) {
              break;
            }
            seenFirstLoad = true;
            continue;
          }
          if (seenFirstLoad &&
              dynStackStoreTo(
                  llvm::dyn_cast<llvm::StoreInst>(&instruction),
                  stackPointer)) {
            rspStoreBetweenLoads = true;
            break;
          }
        }
        if (!seenFirstLoad || rspStoreBetweenLoads) {
          continue;
        }
      }
      auto *candidatePages = llvm::dyn_cast<llvm::BinaryOperator>(
          candidateTarget->getOperand(1));
      if (candidatePages == nullptr ||
          candidatePages->getOpcode() != llvm::Instruction::And ||
          candidatePages->getParent() != headerBB) {
        continue;
      }
      for (int pagesIndex = 0; pagesIndex < 2; ++pagesIndex) {
        int64_t parsed = 0;
        if (dynStackConstInt64(candidatePages->getOperand(pagesIndex),
                               parsed) &&
            parsed == -4096) {
          rsp0 = candidateLoad;
          target = candidateTarget;
          raw = candidatePages->getOperand(1 - pagesIndex);
          break;
        }
      }
      if (rsp0 != nullptr) {
        break;
      }
    }
    if (rsp0 == nullptr) {
      continue;
    }
    llvm::BinaryOperator *rounded = nullptr;
    llvm::GlobalVariable *remReg = nullptr;
    unsigned roundedStoreCount = 0;
    bool targetStoreOk = false;
    for (llvm::Instruction &instruction : *headerBB) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (store == nullptr) {
        continue;
      }
      if (dynStackStoreTo(store, targetReg) &&
          store->getValueOperand() == target) {
        targetStoreOk = true;
      }
      auto *candidateRounded =
          llvm::dyn_cast<llvm::BinaryOperator>(store->getValueOperand());
      if (candidateRounded == nullptr ||
          candidateRounded->getOpcode() != llvm::Instruction::And ||
          candidateRounded->getParent() != headerBB) {
        continue;
      }
      for (int index = 0; index < 2; ++index) {
        int64_t parsed = 0;
        if (candidateRounded->getOperand(index) == raw &&
            dynStackConstInt64(candidateRounded->getOperand(1 - index),
                               parsed) &&
            parsed == -16) {
          auto *global =
              dynStackGlobalFromPointer(store->getPointerOperand());
          if (global != nullptr && global != stackPointer) {
            rounded = candidateRounded;
            remReg = global;
            ++roundedStoreCount;
          }
          break;
        }
      }
    }
    if (!targetStoreOk || roundedStoreCount != 1) {
      continue;
    }
    {
      llvm::SmallPtrSet<llvm::BasicBlock *, 8> expectedPreds;
      expectedPreds.insert(headerBB);
      expectedPreds.insert(loopBB);
      if (!dynStackBlockSetEquals(tailBB, expectedPreds, true)) {
        continue;
      }
    }
    llvm::Value *rem = nullptr;
    bool tailRspStoreOk = false;
    for (llvm::Instruction &instruction : *tailBB) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (!dynStackStoreTo(store, stackPointer)) {
        continue;
      }
      auto *sub = llvm::dyn_cast<llvm::BinaryOperator>(
          store->getValueOperand());
      if (sub == nullptr || sub->getOpcode() != llvm::Instruction::Sub ||
          sub->getParent() != tailBB ||
          !dynStackIsLoadFrom(sub->getOperand(0), stackPointer)) {
        continue;
      }
      rem = sub->getOperand(1);
      tailRspStoreOk = true;
    }
    if (!tailRspStoreOk || rem == nullptr ||
        !dynStackBlockSideEffectsOk(tailBB, stackPointer, remReg, true,
                                    true)) {
      continue;
    }
    llvm::BinaryOperator *remAnd =
        llvm::dyn_cast<llvm::BinaryOperator>(rem);
    bool remOk = false;
    if (remAnd != nullptr &&
        remAnd->getOpcode() == llvm::Instruction::And &&
        remAnd->getParent() == tailBB) {
      for (int index = 0; index < 2; ++index) {
        int64_t parsed = 0;
        if (dynStackIsLoadFrom(remAnd->getOperand(index), remReg) &&
            dynStackConstInt64(remAnd->getOperand(1 - index), parsed) &&
            parsed == 4095 && remAnd->getType()->isIntegerTy(64)) {
          remOk = true;
          break;
        }
      }
    }
    if (!remOk) {
      auto *zext = llvm::dyn_cast<llvm::CastInst>(rem);
      auto *and16 = zext == nullptr
                        ? nullptr
                        : llvm::dyn_cast<llvm::BinaryOperator>(
                              zext->getOperand(0));
      if (zext != nullptr && zext->getOpcode() == llvm::Instruction::ZExt &&
          zext->getParent() == tailBB && and16 != nullptr &&
          and16->getOpcode() == llvm::Instruction::And &&
          and16->getType()->isIntegerTy(16)) {
        for (int index = 0; index < 2; ++index) {
          int64_t parsed = 0;
          auto *call = llvm::dyn_cast<llvm::CallBase>(
              and16->getOperand(index));
          llvm::Function *callee =
              call == nullptr ? nullptr : call->getCalledFunction();
          if (call != nullptr && callee != nullptr &&
              callee->getName().starts_with("notdec.partial_read") &&
              call->arg_size() == 2 &&
              dynStackGlobalFromPointer(call->getArgOperand(0)) == remReg &&
              dynStackConstInt64(call->getArgOperand(1), parsed) &&
              parsed == 0 &&
              dynStackConstInt64(and16->getOperand(1 - index), parsed) &&
              parsed == 4095) {
            remOk = true;
            break;
          }
        }
      }
    }
    if (!remOk) {
      continue;
    }
    // InstCombine may narrow `icmp eq (zext i16 %rem16 to i64), 0` to
    // `icmp eq i16 %rem16, 0`; remember the narrowed operand when present.
    // dynStackConstInt64 accepts ConstantInt of any width up to 64, so the
    // i16 constant 0 needs no special handling.
    auto *remZext = llvm::dyn_cast<llvm::CastInst>(rem);
    llvm::Value *remNarrow = nullptr;
    if (remZext != nullptr &&
        remZext->getOpcode() == llvm::Instruction::ZExt) {
      remNarrow = remZext->getOperand(0);
    }
    auto *tailBranch =
        llvm::dyn_cast_or_null<llvm::BranchInst>(tailBB->getTerminator());
    llvm::BasicBlock *doneBB = nullptr;
    llvm::BasicBlock *tailProbeBB = nullptr;
    if (tailBranch != nullptr && tailBranch->isUnconditional()) {
      doneBB = tailBranch->getSuccessor(0);
    } else {
      llvm::ICmpInst *tailCmp = nullptr;
      for (unsigned index = 0;
           index < (tailBranch == nullptr ? 0
                                           : tailBranch->getNumSuccessors());
           ++index) {
        llvm::BasicBlock *candidateDone = tailBranch->getSuccessor(index);
        llvm::BasicBlock *candidateProbe =
            tailBranch->getSuccessor(1 - index);
        if (dynStackCondBrEqualTo(tailBranch, candidateDone, candidateProbe,
                                  &tailCmp)) {
          int64_t parsed = 0;
          bool operandsOk =
              (tailCmp->getOperand(0) == rem &&
               dynStackConstInt64(tailCmp->getOperand(1), parsed) &&
               parsed == 0) ||
              (tailCmp->getOperand(1) == rem &&
               dynStackConstInt64(tailCmp->getOperand(0), parsed) &&
               parsed == 0) ||
              (remNarrow != nullptr &&
               tailCmp->getOperand(0) == remNarrow &&
               dynStackConstInt64(tailCmp->getOperand(1), parsed) &&
               parsed == 0) ||
              (remNarrow != nullptr &&
               tailCmp->getOperand(1) == remNarrow &&
               dynStackConstInt64(tailCmp->getOperand(0), parsed) &&
               parsed == 0);
          if (operandsOk) {
            doneBB = candidateDone;
            tailProbeBB = candidateProbe;
          }
          break;
        }
      }
    }
    if (doneBB == nullptr) {
      continue;
    }
    if (tailProbeBB != nullptr) {
      llvm::SmallPtrSet<llvm::BasicBlock *, 8> expectedPreds;
      expectedPreds.insert(tailBB);
      llvm::SmallPtrSet<llvm::BasicBlock *, 8> expectedSuccs;
      expectedSuccs.insert(doneBB);
      if (!dynStackBlockSetEquals(tailProbeBB, expectedPreds, true) ||
          !dynStackBlockSetEquals(tailProbeBB, expectedSuccs, false) ||
          !dynStackBlockSideEffectsOk(tailProbeBB, stackPointer, nullptr,
                                      false, false)) {
        continue;
      }
    }
    {
      llvm::SmallPtrSet<llvm::BasicBlock *, 8> expectedPreds;
      expectedPreds.insert(tailBB);
      if (tailProbeBB != nullptr) {
        expectedPreds.insert(tailProbeBB);
      }
      if (!dynStackBlockSetEquals(doneBB, expectedPreds, true)) {
        continue;
      }
    }
    bool doneHasPhi = false;
    for (llvm::Instruction &instruction : *doneBB) {
      doneHasPhi |= llvm::isa<llvm::PHINode>(instruction);
    }
    if (doneHasPhi) {
      continue;
    }
    llvm::LoadInst *firstRspLoad = nullptr;
    for (llvm::Instruction &instruction : *doneBB) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (load != nullptr && dynStackIsLoadFrom(load, stackPointer)) {
        firstRspLoad = load;
        break;
      }
    }
    DynStackAlignedInfo bufInfo;
    bool bufOk = false;
    if (firstRspLoad != nullptr) {
      for (llvm::Instruction &instruction : *doneBB) {
        DynStackAlignedInfo candidate;
        if (!dynStackParseAligned(&instruction, stackPointer, candidate) ||
            candidate.RspLoad != firstRspLoad ||
            !dynStackResolveIntermediate(doneBB, candidate, stackPointer)) {
          continue;
        }
        bufInfo = candidate;
        bufOk = true;
        break;
      }
    }
    if (!bufOk) {
      continue;
    }
    llvm::SmallPtrSet<llvm::BasicBlock *, 8> deadBlocks;
    deadBlocks.insert(loopBB);
    deadBlocks.insert(tailBB);
    if (tailProbeBB != nullptr) {
      deadBlocks.insert(tailProbeBB);
    }
    bool deadValueEscapes = false;
    for (llvm::BasicBlock *dead : deadBlocks) {
      for (llvm::Instruction &instruction : *dead) {
        for (llvm::User *user : instruction.users()) {
          auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
          if (userInst == nullptr ||
              !deadBlocks.count(userInst->getParent())) {
            deadValueEscapes = true;
            break;
          }
        }
        if (deadValueEscapes) {
          break;
        }
      }
      if (deadValueEscapes) {
        break;
      }
    }
    if (deadValueEscapes) {
      continue;
    }
    llvm::IRBuilder<> headerBuilder(headerBB,
                                    headerBranch->getIterator());
    auto *dynAlloca = headerBuilder.CreateAlloca(
        llvm::Type::getInt8Ty(function->getContext()), rounded,
        "notdec_stack.dyn_alloca");
    dynAlloca->setAlignment(llvm::Align(bufInfo.Alignment));
    llvm::Value *dynInt = headerBuilder.CreatePtrToInt(
        dynAlloca, llvm::Type::getInt64Ty(function->getContext()),
        "notdec_stack.dyn_alloca.int");
    llvm::Value *remStoreValue = headerBuilder.CreateAnd(
        rounded,
        llvm::ConstantInt::get(
            llvm::Type::getInt64Ty(function->getContext()), 4095));
    llvm::Type *remType = remReg->getValueType();
    if (!remType->isIntegerTy(64)) {
      if (remType->isIntegerTy() &&
          remType->getIntegerBitWidth() < 64) {
        remStoreValue = headerBuilder.CreateTrunc(
            remStoreValue, remType, "notdec_stack.dyn_alloca.rem");
      } else if (remType->isIntegerTy()) {
        remStoreValue = headerBuilder.CreateZExt(
            remStoreValue, remType, "notdec_stack.dyn_alloca.rem");
      } else {
        continue;
      }
    }
    headerBuilder.CreateStore(remStoreValue, remReg);
    headerBranch->eraseFromParent();
    headerBuilder.SetInsertPoint(headerBB);
    headerBuilder.CreateBr(doneBB);
    bufInfo.Aligned->replaceAllUsesWith(dynInt);
    if (bufInfo.IntermediateStore != nullptr) {
      bufInfo.IntermediateStore->eraseFromParent();
    }
    llvm::RecursivelyDeleteTriviallyDeadInstructions(bufInfo.Aligned);
    llvm::SmallVector<llvm::BasicBlock *, 4> deadOrder;
    if (tailProbeBB != nullptr) {
      deadOrder.push_back(tailProbeBB);
    }
    deadOrder.push_back(tailBB);
    deadOrder.push_back(loopBB);
    for (llvm::BasicBlock *dead : deadOrder) {
      llvm::SmallVector<llvm::Instruction *, 16> deadInstructions;
      for (llvm::Instruction &instruction : *dead) {
        deadInstructions.push_back(&instruction);
      }
      for (auto iterator = deadInstructions.rbegin();
           iterator != deadInstructions.rend(); ++iterator) {
        (*iterator)->eraseFromParent();
      }
      dead->eraseFromParent();
    }
    return true;
  }
  return false;
}

static bool rewriteDynamicStackAllocas(
    llvm::Function &function, llvm::GlobalVariable *stackPointer,
    llvm::StringRef stackRegisterName) {
  if (stackRegisterName != "RSP" || stackPointer == nullptr ||
      function.getParent() == nullptr) {
    return false;
  }
  llvm::Module *module = function.getParent();
  llvm::GlobalVariable *framePointer = findFramePointerGlobal(*module, "RBP");
  if (framePointer == nullptr) {
    return false;
  }
  llvm::BasicBlock &entry = function.getEntryBlock();
  llvm::Value *setterValue = nullptr;
  bool entryOk = false;
  for (llvm::Instruction &instruction : entry) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (!dynStackStoreTo(store, framePointer)) {
      continue;
    }
    llvm::Value *value = store->getValueOperand();
    int64_t parsed = 0;
    if (dynStackIsLoadFrom(value, stackPointer) ||
        dynStackAddLoadConst(value, stackPointer, parsed)) {
      setterValue = value;
      entryOk = true;
      break;
    }
  }
  if (!entryOk) {
    return false;
  }
  // Phase 0 (replaceFramePointerLoads) folds an epilogue
  // `add (load @RBP), -40` into `add setterValue, -40`; accept that folded
  // form as the tail restore too.
  auto isAddSetterValueConst = [](llvm::Value *candidate,
                                  llvm::Value *setter,
                                  int64_t &constantOut) {
    auto *add = llvm::dyn_cast_or_null<llvm::BinaryOperator>(candidate);
    if (add == nullptr || add->getOpcode() != llvm::Instruction::Add) {
      return false;
    }
    for (int index = 0; index < 2; ++index) {
      int64_t parsed = 0;
      if (add->getOperand(index) == setter &&
          dynStackConstInt64(add->getOperand(1 - index), parsed)) {
        constantOut = parsed;
        return true;
      }
    }
    return false;
  };
  bool tailOk = false;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &instruction : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (!dynStackStoreTo(store, stackPointer)) {
        continue;
      }
      llvm::Value *value = store->getValueOperand();
      int64_t parsed = 0;
      if (dynStackIsLoadFrom(value, framePointer) ||
          dynStackAddLoadConst(value, framePointer, parsed) ||
          (&block != &entry && value == setterValue) ||
          (&block != &entry &&
           isAddSetterValueConst(value, setterValue, parsed))) {
        tailOk = true;
        break;
      }
    }
    if (tailOk) {
      break;
    }
  }
  if (!tailOk) {
    return false;
  }
  bool changed = false;
  for (unsigned iteration = 0;
       iteration < 16 && dynStackRewriteProbeLoopOnce(&function, stackPointer);
       ++iteration) {
    changed = true;
  }
  llvm::SmallVector<llvm::BasicBlock *, 16> blocks;
  for (llvm::BasicBlock &block : function) {
    blocks.push_back(&block);
  }
  for (llvm::BasicBlock *block : blocks) {
    changed |= dynStackRewriteMode1Block(block, stackPointer);
  }
  return changed;
}

// Win64 shadow space: [RSP_entry + 8, RSP_entry + 40) is the 32-byte home
// area of the first four integer parameters.  MSVC also uses it for
// callee-saved register spills and locals, so fold its provably local
// accesses into non-aliasing allocas (one per 8-byte bucket when possible).
// A real va_start prologue writes >=2 incoming argument registers into
// distinct 8-byte slots and keeps escaping integer addresses into the same
// area; keep that layout contiguous for the vararg recovery pass.
struct ShadowSpaceAllocas {
  llvm::AllocaInst *Whole = nullptr;
  std::map<int64_t, llvm::AllocaInst *> Buckets;
  bool Ambiguous = false;
};

std::optional<uint64_t> byteArrayAllocaSize(llvm::AllocaInst &alloca) {
  auto *arrayType = llvm::dyn_cast<llvm::ArrayType>(alloca.getAllocatedType());
  auto *count =
      llvm::dyn_cast_or_null<llvm::ConstantInt>(alloca.getArraySize());
  if (arrayType == nullptr || count == nullptr ||
      !arrayType->getElementType()->isIntegerTy(8)) {
    return std::nullopt;
  }
  const llvm::APInt &countValue = count->getValue();
  if (countValue.getActiveBits() > 64) {
    return std::nullopt;
  }
  uint64_t elementCount = arrayType->getNumElements();
  uint64_t allocaCount = countValue.getZExtValue();
  if (elementCount == 0 || allocaCount == 0 ||
      elementCount > std::numeric_limits<uint64_t>::max() / allocaCount) {
    return std::nullopt;
  }
  return elementCount * allocaCount;
}

std::optional<int64_t> shadowBucketBase(llvm::StringRef name) {
  if (name == "notdec_stack.shadow") {
    return 8;
  }
  const llvm::StringRef prefix("notdec_stack.shadow.");
  if (!name.starts_with(prefix)) {
    return std::nullopt;
  }
  llvm::StringRef suffix = name.drop_front(prefix.size());
  int64_t base = 0;
  if (suffix.getAsInteger(10, base)) {
    return std::nullopt;
  }
  if (base != 8 && base != 16 && base != 24 && base != 32) {
    return std::nullopt;
  }
  return base;
}

ShadowSpaceAllocas findShadowSpaceAllocas(llvm::Function &function) {
  ShadowSpaceAllocas result;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &instruction : block) {
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
      if (alloca == nullptr || !alloca->hasName() ||
          !alloca->getName().starts_with("notdec_stack.shadow")) {
        continue;
      }
      if (alloca->getName() == "notdec_stack.shadow") {
        if (result.Whole != nullptr) {
          result.Ambiguous = true;
          return result;
        }
        result.Whole = alloca;
        continue;
      }
      std::optional<int64_t> base = shadowBucketBase(alloca->getName());
      if (!base) {
        result.Ambiguous = true;
        return result;
      }
      if (!result.Buckets.emplace(*base, alloca).second) {
        result.Ambiguous = true;
        return result;
      }
    }
  }
  if (result.Whole != nullptr && !result.Buckets.empty()) {
    result.Ambiguous = true;
  }
  return result;
}

bool isWin64ArgumentRegisterGlobal(const llvm::GlobalVariable &global) {
  if (global.getMetadata("notdec.register") == nullptr) {
    return false;
  }
  std::string name = registerName(global);
  return name == "RCX" || name == "RDX" || name == "R8" || name == "R9";
}

bool valueDerivedFromWin64ArgumentRegister(
    llvm::Value *value, llvm::SmallPtrSetImpl<llvm::Value *> &seen,
    unsigned depth = 0) {
  if (value == nullptr || depth > 8) {
    return false;
  }
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return false;
  }
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
    llvm::StringRef name = argument->getName();
    for (llvm::StringRef registerName :
         {"RCX", "RDX", "R8", "R9"}) {
      if (name == registerName ||
          (name.size() > registerName.size() &&
           name.starts_with(registerName) &&
           (name[registerName.size()] == '.' ||
            name[registerName.size()] == '_'))) {
        return true;
      }
    }
    return false;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    return global != nullptr && isWin64ArgumentRegisterGlobal(*global);
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    if (std::optional<NativeRegisterPartialReadInfo> partial =
            parseNativeRegisterPartialRead(*call)) {
      if (partial->Global != nullptr &&
          isWin64ArgumentRegisterGlobal(*partial->Global)) {
        return true;
      }
    }
    if (std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*call)) {
      if (boundary->Kind == NativeRegisterBoundaryKind::Entry &&
          boundary->Global != nullptr &&
          isWin64ArgumentRegisterGlobal(*boundary->Global)) {
        return true;
      }
    }
    return false;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return valueDerivedFromWin64ArgumentRegister(cast->getOperand(0), seen,
                                                 depth + 1);
  }
  if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
    return valueDerivedFromWin64ArgumentRegister(freeze->getOperand(0), seen,
                                                 depth + 1);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (valueDerivedFromWin64ArgumentRegister(incoming, seen, depth + 1)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return valueDerivedFromWin64ArgumentRegister(select->getTrueValue(), seen,
                                                 depth + 1) ||
           valueDerivedFromWin64ArgumentRegister(select->getFalseValue(), seen,
                                                 depth + 1);
  }
  return false;
}

bool integerAddressEscapes(llvm::Value *value) {
  for (llvm::User *user : value->users()) {
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
      for (llvm::User *pointerUser : intToPtr->users()) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(pointerUser)) {
          if (load->getPointerOperand() == intToPtr) {
            continue;
          }
        } else if (auto *store =
                       llvm::dyn_cast<llvm::StoreInst>(pointerUser)) {
          if (store->getPointerOperand() == intToPtr) {
            continue;
          }
        }
        return true;
      }
      continue;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
      if ((binary->getOpcode() == llvm::Instruction::Add ||
           binary->getOpcode() == llvm::Instruction::Sub) &&
          (llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
           llvm::isa<llvm::ConstantInt>(binary->getOperand(1)))) {
        continue;
      }
    }
    return true;
  }
  return false;
}

bool intervalOverlapsWin64Shadow(int64_t offset, uint64_t size) {
  if (size == 0 || offset >= 40) {
    return false;
  }
  if (offset >= 8) {
    return true;
  }
  return size > (static_cast<uint64_t>(8) -
                 static_cast<uint64_t>(offset));
}

bool intervalContainedInWin64Shadow(int64_t offset, uint64_t size) {
  return offset >= 8 && offset < 40 && size != 0 &&
         size <= static_cast<uint64_t>(40 - offset);
}

bool rewriteFunctionStackAccesses(llvm::Function &function,
                                  llvm::StringRef stackRegisterName,
                                  NativeStackFrameRewriteSummary &summary) {
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return false;
  }
  NativeStackFrameAllocaInfo existingFrame =
      findNativeStackFrameAlloca(function);
  if (existingFrame.Ambiguous) {
    return false;
  }
  llvm::AllocaInst *storage = existingFrame.Storage;
  int64_t frameLow = existingFrame.FrameLow;
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(*module, stackRegisterName);
  if (stackPointer == nullptr) {
    return false;
  }
  bool changed =
      rewriteDynamicStackAllocas(function, stackPointer, stackRegisterName);
  NativeStackAddressAnalysis addresses(function, stackPointer,
                                       stackRegisterName);
  const llvm::DataLayout &layout = module->getDataLayout();
  std::vector<StackFrameAddressValue> integerAddresses;
  std::vector<StackFrameAddressValue> pointerAddresses;
  std::optional<int64_t> low;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &instruction : block) {
      auto *pointer = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction);
      if (pointer == nullptr) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          addresses.addressForPointer(pointer);
      if (!address ||
          address->Kind != NativeStackAddressKind::EntryStackPointer ||
          address->Offset >= 0) {
        continue;
      }

      bool localOnly = !pointer->use_empty();
      for (llvm::User *user : pointer->users()) {
        auto *memory = llvm::dyn_cast<llvm::Instruction>(user);
        bool isPointerOperand =
            (memory != nullptr && llvm::isa<llvm::LoadInst>(memory) &&
             llvm::cast<llvm::LoadInst>(memory)->getPointerOperand() ==
                 pointer) ||
            (memory != nullptr && llvm::isa<llvm::StoreInst>(memory) &&
             llvm::cast<llvm::StoreInst>(memory)->getPointerOperand() ==
                 pointer);
        std::optional<uint64_t> size = memory == nullptr
                                           ? std::nullopt
                                           : memoryAccessSize(layout, *memory);
        uint64_t bytesBelowEntry =
            static_cast<uint64_t>(-(address->Offset + 1)) + 1;
        if (!isPointerOperand || !size || *size == 0 ||
            *size > bytesBelowEntry) {
          localOnly = false;
          break;
        }
      }
      if (!localOnly) {
        continue;
      }
      pointerAddresses.push_back({pointer, address->Offset});
      low = low ? std::min(*low, address->Offset) : address->Offset;
    }
  }
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (!instruction.getType()->isIntegerTy()) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForIntegerValue(&instruction);
    if (!address ||
        address->Kind != NativeStackAddressKind::EntryStackPointer ||
        address->Offset >= 0) {
      continue;
    }
    std::set<llvm::Value *> seen;
    if (valueFeedsStackPointerStore(instruction, *stackPointer, seen)) {
      continue;
    }
    seen.clear();
    if (valueFeedsEntryStackInput(instruction, addresses, seen)) {
      continue;
    }
    integerAddresses.push_back({&instruction, address->Offset});
    low = low ? std::min(*low, address->Offset) : address->Offset;
  }
  bool enableWin64ShadowSpace = false;
  if (std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(*module)) {
    enableWin64ShadowSpace = isX86_64Win64Abi(*abi);
  }
  bool win64ShadowSkip = !enableWin64ShadowSpace;
  bool win64ShadowCrossBucket = false;
  std::set<int64_t> win64ShadowBuckets;
  std::vector<StackFrameAddressValue> shadowPointerAddresses;
  std::vector<StackFrameAddressValue> shadowIntegerAddresses;
  std::vector<std::pair<int64_t, uint64_t>> shadowAccessRanges;
  if (enableWin64ShadowSpace) {
    // Soundness guard: recognize a Win64 va_start prologue before folding any
    // of the 32-byte shadow space.  Real va_start saves at least two incoming
    // argument registers into distinct 8-byte slots and exposes an integer
    // address into that contiguous save area.
    std::set<int64_t> argumentRegisterStoreSlots;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      if (store == nullptr) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          addresses.addressForPointer(store->getPointerOperand());
      if (!address ||
          address->Kind != NativeStackAddressKind::EntryStackPointer) {
        continue;
      }
      std::optional<uint64_t> size = memoryAccessSize(layout, *store);
      if (!size || *size == 0 ||
          !intervalOverlapsWin64Shadow(address->Offset, *size)) {
        continue;
      }
      llvm::SmallPtrSet<llvm::Value *, 8> seen;
      if (!valueDerivedFromWin64ArgumentRegister(
              store->getValueOperand(), seen)) {
        continue;
      }
      for (int64_t slot : {8, 16, 24, 32}) {
        if (address->Offset <= slot &&
            *size >= static_cast<uint64_t>(slot + 8 - address->Offset)) {
          argumentRegisterStoreSlots.insert(slot);
        }
      }
    }

    bool unsupported = false;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        auto *pointer = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction);
        if (pointer == nullptr || pointer->use_empty()) {
          continue;
        }
        std::optional<NativeStackAddress> address =
            addresses.addressForPointer(pointer);
        if (!address ||
            address->Kind != NativeStackAddressKind::EntryStackPointer) {
          continue;
        }
        int64_t offset = address->Offset;
        bool direct = true;
        std::vector<uint64_t> sizes;
        for (llvm::User *user : pointer->users()) {
          auto *memory = llvm::dyn_cast<llvm::Instruction>(user);
          bool isPointerOperand =
              (memory != nullptr && llvm::isa<llvm::LoadInst>(memory) &&
               llvm::cast<llvm::LoadInst>(memory)->getPointerOperand() ==
                   pointer) ||
              (memory != nullptr && llvm::isa<llvm::StoreInst>(memory) &&
               llvm::cast<llvm::StoreInst>(memory)->getPointerOperand() ==
                   pointer);
          std::optional<uint64_t> size =
              memory == nullptr ? std::nullopt
                                : memoryAccessSize(layout, *memory);
          if (!isPointerOperand || !size || *size == 0) {
            direct = false;
            break;
          }
          sizes.push_back(*size);
        }
        bool overlapsShadow = false;
        bool containsAll = true;
        for (uint64_t size : sizes) {
          if (!intervalOverlapsWin64Shadow(offset, size)) {
            continue;
          }
          overlapsShadow = true;
          if (!intervalContainedInWin64Shadow(offset, size)) {
            containsAll = false;
            break;
          }
        }
        if (!overlapsShadow) {
          continue;
        }
        if (!direct || !containsAll) {
          unsupported = true;
          continue;
        }
        bool alreadyAdded = false;
        for (const StackFrameAddressValue &candidate :
             shadowPointerAddresses) {
          if (candidate.Instruction == pointer) {
            alreadyAdded = true;
            break;
          }
        }
        if (!alreadyAdded) {
          shadowPointerAddresses.push_back({pointer, offset});
        }
        for (uint64_t size : sizes) {
          if (intervalOverlapsWin64Shadow(offset, size)) {
            shadowAccessRanges.push_back({offset, size});
          }
        }
      }
    }

    bool hasEscapingShadowIntegerAddress = false;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (!instruction.getType()->isIntegerTy()) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          addresses.addressForIntegerValue(&instruction);
      if (!address ||
          address->Kind != NativeStackAddressKind::EntryStackPointer ||
          address->Offset < 8 || address->Offset >= 40) {
        continue;
      }
      std::set<llvm::Value *> seen;
      if (valueFeedsStackPointerStore(instruction, *stackPointer, seen)) {
        continue;
      }
      seen.clear();
      bool escapes = integerAddressEscapes(&instruction);
      if (valueFeedsEntryStackInput(instruction, addresses, seen) &&
          !escapes) {
        continue;
      }
      if (escapes) {
        hasEscapingShadowIntegerAddress = true;
      }
      shadowIntegerAddresses.push_back({&instruction, address->Offset});
    }

    bool suspectedVaStart =
        argumentRegisterStoreSlots.size() >= 2 &&
        hasEscapingShadowIntegerAddress;
    if (suspectedVaStart || unsupported) {
      win64ShadowSkip = true;
      shadowPointerAddresses.clear();
      shadowIntegerAddresses.clear();
      shadowAccessRanges.clear();
    } else if (shadowPointerAddresses.empty() &&
               shadowIntegerAddresses.empty()) {
      win64ShadowSkip = true;
    } else {
      for (const auto &[offset, size] : shadowAccessRanges) {
        int64_t bucketIndex = (offset - 8) / 8;
        int64_t bucketBase = 8 + bucketIndex * 8;
        if (size > static_cast<uint64_t>(bucketBase + 8 - offset)) {
          win64ShadowCrossBucket = true;
          break;
        }
        win64ShadowBuckets.insert(bucketBase);
      }
      if (!win64ShadowCrossBucket) {
        for (const StackFrameAddressValue &address : shadowIntegerAddresses) {
          if (address.Offset % 8 != 0) {
            win64ShadowCrossBucket = true;
            break;
          }
          win64ShadowBuckets.insert(8 + ((address.Offset - 8) / 8) * 8);
        }
      }
    }
  }
  // Dynamic aligned-stack candidates: RelativeStackPointer values whose base
  // is a single provable `and(entrySP + preAlign, mask)` instruction.
  std::vector<AlignedStackFrameAddressValue> alignedPointerAddresses;
  std::vector<AlignedStackFrameAddressValue> alignedIntegerAddresses;
  std::optional<AlignedStackBaseInfo> alignedInfo;
  llvm::Value *alignedBaseValue = nullptr;
  bool alignedAbandoned = false;
  std::optional<int64_t> alignedLow;
  bool hasExistingAlignedAlloca = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr &&
        isNativeStackAlloca(*alloca, /*includeAligned=*/true,
                            /*includeShadow=*/false) &&
        !isNativeStackAlloca(*alloca, /*includeAligned=*/false,
                             /*includeShadow=*/false)) {
      hasExistingAlignedAlloca = true;
    }
  }
  std::set<llvm::Value *> alignedBases;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &instruction : block) {
      auto *pointer = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction);
      if (pointer == nullptr) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          addresses.addressForPointer(pointer);
      if (!address ||
          address->Kind != NativeStackAddressKind::RelativeStackPointer) {
        continue;
      }
      std::optional<AlignedStackBaseInfo> info =
          alignedStackBaseInfo(address->Base, addresses);
      if (!info) {
        continue;
      }
      alignedBases.insert(address->Base);
      if (alignedBaseValue == nullptr) {
        alignedBaseValue = address->Base;
        alignedInfo = info;
      }
      if (pointer->use_empty()) {
        continue;
      }
      if (address->Offset >= 0) {
        alignedAbandoned = true;
        continue;
      }
      bool localOnly = !pointer->use_empty();
      for (llvm::User *user : pointer->users()) {
        auto *memory = llvm::dyn_cast<llvm::Instruction>(user);
        bool isPointerOperand =
            (memory != nullptr && llvm::isa<llvm::LoadInst>(memory) &&
             llvm::cast<llvm::LoadInst>(memory)->getPointerOperand() ==
                 pointer) ||
            (memory != nullptr && llvm::isa<llvm::StoreInst>(memory) &&
             llvm::cast<llvm::StoreInst>(memory)->getPointerOperand() ==
                 pointer);
        std::optional<uint64_t> size = memory == nullptr
                                           ? std::nullopt
                                           : memoryAccessSize(layout, *memory);
        uint64_t bytesBelowBase =
            static_cast<uint64_t>(-(address->Offset + 1)) + 1;
        if (!isPointerOperand || !size || *size == 0 ||
            *size > bytesBelowBase) {
          localOnly = false;
          break;
        }
      }
      if (!localOnly) {
        alignedAbandoned = true;
        continue;
      }
      alignedPointerAddresses.push_back(
          {pointer, address->Offset, address->Base});
      alignedLow = alignedLow ? std::min(*alignedLow, address->Offset)
                              : address->Offset;
    }
  }
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (!instruction.getType()->isIntegerTy()) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForIntegerValue(&instruction);
    if (!address ||
        address->Kind != NativeStackAddressKind::RelativeStackPointer ||
        address->Offset >= 0) {
      continue;
    }
    std::optional<AlignedStackBaseInfo> info =
        alignedStackBaseInfo(address->Base, addresses);
    if (!info) {
      continue;
    }
    alignedBases.insert(address->Base);
    if (alignedBaseValue == nullptr) {
      alignedBaseValue = address->Base;
      alignedInfo = info;
    }
    std::set<llvm::Value *> seen;
    if (valueFeedsStackPointerStore(instruction, *stackPointer, seen)) {
      continue;
    }
    seen.clear();
    if (valueFeedsAlignedStackInput(instruction, addresses, address->Base,
                                    seen)) {
      continue;
    }
    alignedIntegerAddresses.push_back(
        {&instruction, address->Offset, address->Base});
    alignedLow = alignedLow ? std::min(*alignedLow, address->Offset)
                            : address->Offset;
  }
  if (alignedBases.size() != 1 || hasExistingAlignedAlloca ||
      (alignedPointerAddresses.empty() && alignedIntegerAddresses.empty())) {
    alignedAbandoned = true;
  }
  std::optional<int64_t> entryLow;
  if (existingFrame.Storage != nullptr) {
    entryLow = existingFrame.FrameLow;
  }
  if (low) {
    entryLow = entryLow ? std::min(*entryLow, *low) : *low;
  }
  if (entryLow && alignedInfo && *entryLow < alignedInfo->PreAlignOffset) {
    alignedAbandoned = true;
  }
  uint64_t alignedSize = 0;
  if (alignedLow) {
    alignedSize = static_cast<uint64_t>(-*alignedLow);
    if (alignedSize >
        static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
      alignedAbandoned = true;
    }
  }
  bool alignedEligible = !alignedAbandoned && alignedInfo.has_value() &&
                         alignedLow.has_value() && alignedSize != 0;

  // Frame-tail sentinel candidates (cleanup stage only): EntryStackPointer
  // offsets at or past the entry point that only feed frame comparisons.
  std::vector<StackFrameAddressValue> sentinelAddresses;
  llvm::AllocaInst *preExistingStorage = existingFrame.Storage;
  if (preExistingStorage != nullptr) {
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (!instruction.getType()->isIntegerTy() ||
          llvm::isa<llvm::PHINode>(&instruction)) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          addresses.addressForIntegerValue(&instruction);
      if (!address ||
          address->Kind != NativeStackAddressKind::EntryStackPointer ||
          address->Offset < 0) {
        continue;
      }
      std::set<llvm::Value *> seen;
      if (valueFeedsStackPointerStore(instruction, *stackPointer, seen)) {
        continue;
      }
      if (!isFrameRelativeSentinel(instruction, *preExistingStorage)) {
        continue;
      }
      sentinelAddresses.push_back({&instruction, address->Offset});
    }
  }

  uint64_t rewrittenTotal = 0;
  llvm::AllocaInst *createdEntryStorage = nullptr;
  bool entryEligible = low.has_value() &&
                       !(pointerAddresses.empty() && integerAddresses.empty());
  if (entryEligible && storage == nullptr &&
      static_cast<uint64_t>(-*low) >
          static_cast<uint64_t>(std::numeric_limits<uint32_t>::max())) {
    entryEligible = false;
  }
  if (entryEligible && storage != nullptr && *low < frameLow) {
    // The existing alloca does not cover the full native range.  Extending it
    // would require rewriting every old user; stay conservative instead of
    // creating a second, non-aliasing alloca.
    entryEligible = false;
  }
  if (entryEligible) {
  if (storage == nullptr) {
    uint64_t frameSize = static_cast<uint64_t>(-*low);
    llvm::IRBuilder<> entryBuilder(&function.getEntryBlock(),
                                   function.getEntryBlock().begin());
    auto *byteType = llvm::Type::getInt8Ty(function.getContext());
    auto *arrayType = llvm::ArrayType::get(byteType, frameSize);
    storage =
        entryBuilder.CreateAlloca(arrayType, nullptr, "notdec_stack.native");
    storage->setAlignment(llvm::Align(16));
    createdEntryStorage = storage;
    frameLow = *low;
  }

  // Every frame-derived value lives in one cluster directly after the alloca.
  // The rewrite runs twice in one pipeline (the early rewrite and the late
  // cleanup) and the second run reuses the slot GEPs of the first one, so a
  // reused GEP is moved back into the cluster: the values created below are
  // inserted there as well, and a reused pointer that stayed at its old, later
  // position would be used before its definition by the new ptrtoint.
  llvm::Instruction *clusterTail = storage;
  std::map<int64_t, llvm::Value *> stackPointers;
  std::map<std::pair<int64_t, llvm::Type *>, llvm::Value *> stackIntegers;
  if (existingFrame.Storage != nullptr) {
    // Reuse existing GEPs for already-localized offsets so a late cleanup pass
    // keeps aliasing the same alloca slot instead of cloning an equivalent
    // pointer with a different identity.
    for (llvm::User *user : storage->users()) {
      auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user);
      if (gep == nullptr || gep->getPointerOperand() != storage) {
        continue;
      }
      llvm::APInt byteOffset(
          layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
      if (!gep->accumulateConstantOffset(layout, byteOffset)) {
        continue;
      }
      int64_t nativeOffset =
          frameLow + static_cast<int64_t>(byteOffset.getSExtValue());
      if (!stackPointers.emplace(nativeOffset, gep).second) {
        continue;
      }
      gep->moveAfter(clusterTail);
      clusterTail = gep;
    }
  }
  llvm::IRBuilder<> stackValueBuilder(storage->getParent(),
                                      std::next(clusterTail->getIterator()));
  auto stackPointerForOffset = [&](int64_t offset) -> llvm::Value * {
    auto found = stackPointers.find(offset);
    if (found != stackPointers.end()) {
      return found->second;
    }
    llvm::Value *pointer = createStackFramePointer(
        stackValueBuilder, *storage, frameLow, offset,
        "notdec_stack.native.ptr");
    stackPointers[offset] = pointer;
    return pointer;
  };
  auto stackIntegerForOffset = [&](int64_t offset,
                                   llvm::Type *integerType) -> llvm::Value * {
    auto key = std::make_pair(offset, integerType);
    auto found = stackIntegers.find(key);
    if (found != stackIntegers.end()) {
      return found->second;
    }
    llvm::Value *integer = stackValueBuilder.CreatePtrToInt(
        stackPointerForOffset(offset), integerType, "notdec_stack.native.int");
    stackIntegers[key] = integer;
    return integer;
  };
  uint64_t rewritten = 0;
  for (const StackFrameAddressValue &address : pointerAddresses) {
    if (address.Instruction->getParent() == nullptr) {
      continue;
    }
    llvm::Value *localPointer = stackPointerForOffset(address.Offset);
    address.Instruction->replaceAllUsesWith(localPointer);
    ++rewritten;
  }

  for (const StackFrameAddressValue &address : integerAddresses) {
    if (address.Instruction->getParent() == nullptr ||
        address.Instruction->use_empty()) {
      continue;
    }
    llvm::Value *localInteger =
        stackIntegerForOffset(address.Offset, address.Instruction->getType());
    address.Instruction->replaceAllUsesWith(localInteger);
    ++rewritten;
  }

  for (const StackFrameAddressValue &address : pointerAddresses) {
    if (address.Instruction->getParent() != nullptr &&
        address.Instruction->use_empty()) {
      llvm::RecursivelyDeleteTriviallyDeadInstructions(address.Instruction);
    }
  }
  for (const StackFrameAddressValue &address : integerAddresses) {
    if (address.Instruction->getParent() != nullptr &&
        address.Instruction->use_empty()) {
      llvm::RecursivelyDeleteTriviallyDeadInstructions(address.Instruction);
    }
  }
  if (rewritten == 0) {
    if (createdEntryStorage != nullptr && createdEntryStorage->use_empty()) {
      createdEntryStorage->eraseFromParent();
    }
  } else {
    attachNativeFrameKeepAlive(function, *storage);
    rewrittenTotal += rewritten;
  }
  } // entryEligible

  if (alignedEligible) {
    // Collect aligned-frame callsite SP offsets before rewriting/deleting the
    // aligned address instructions that `addresses` was built from.  DRAP
    // aligned frames have no static EntrySP base, so the offset is recorded
    // relative to the aligned alloca start and tagged as "aligned" to keep it
    // disjoint from notdec_stack.native metadata.
    std::vector<std::pair<llvm::CallBase *, int64_t>> alignedCallsiteSpOffsets;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr || call->isInlineAsm()) {
        continue;
      }
      if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
          callInst != nullptr && callInst->isTailCall()) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr &&
          (callee->isIntrinsic() ||
           callee->getName().starts_with("notdec."))) {
        continue;
      }
      if (call->getMetadata("notdec.callsite_sp_offset") != nullptr) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          addresses.stackPointerBefore(*call);
      if (!address ||
          address->Kind != NativeStackAddressKind::RelativeStackPointer ||
          address->Base != alignedBaseValue) {
        continue;
      }
      int64_t frameOffset = 0;
      if (__builtin_sub_overflow(address->Offset, *alignedLow, &frameOffset)) {
        continue;
      }
      if (frameOffset < 0 ||
          static_cast<uint64_t>(frameOffset) >= alignedSize) {
        continue;
      }
      alignedCallsiteSpOffsets.emplace_back(call, frameOffset);
    }
    uint64_t alignment = std::clamp<uint64_t>(
        alignedInfo->Alignment, 16,
        static_cast<uint64_t>(llvm::Value::MaximumAlignment));
    llvm::IRBuilder<> entryBuilder(&function.getEntryBlock(),
                                   function.getEntryBlock().begin());
    auto *byteType = llvm::Type::getInt8Ty(function.getContext());
    auto *arrayType = llvm::ArrayType::get(byteType, alignedSize);
    llvm::AllocaInst *alignedStorage = entryBuilder.CreateAlloca(
        arrayType, nullptr, "notdec_stack.aligned");
    alignedStorage->setAlignment(llvm::Align(alignment));
    llvm::IRBuilder<> alignedBuilder(
        alignedStorage->getParent(),
        std::next(alignedStorage->getIterator()));
    std::map<int64_t, llvm::Value *> alignedPointers;
    std::map<std::pair<int64_t, llvm::Type *>, llvm::Value *> alignedIntegers;
    auto alignedPointerForOffset = [&](int64_t offset) -> llvm::Value * {
      auto found = alignedPointers.find(offset);
      if (found != alignedPointers.end()) {
        return found->second;
      }
      llvm::Value *pointer = createStackFramePointer(
          alignedBuilder, *alignedStorage, *alignedLow, offset,
          "notdec_stack.aligned.ptr");
      alignedPointers[offset] = pointer;
      return pointer;
    };
    auto alignedIntegerForOffset = [&](int64_t offset,
                                       llvm::Type *integerType) -> llvm::Value * {
      auto key = std::make_pair(offset, integerType);
      auto found = alignedIntegers.find(key);
      if (found != alignedIntegers.end()) {
        return found->second;
      }
      llvm::Value *integer = alignedBuilder.CreatePtrToInt(
          alignedPointerForOffset(offset), integerType,
          "notdec_stack.aligned.int");
      alignedIntegers[key] = integer;
      return integer;
    };
    uint64_t alignedRewritten = 0;
    for (const AlignedStackFrameAddressValue &address :
         alignedPointerAddresses) {
      if (address.Instruction->getParent() == nullptr) {
        continue;
      }
      llvm::Value *localPointer = alignedPointerForOffset(address.Offset);
      address.Instruction->replaceAllUsesWith(localPointer);
      ++alignedRewritten;
    }
    for (const AlignedStackFrameAddressValue &address :
         alignedIntegerAddresses) {
      if (address.Instruction->getParent() == nullptr ||
          address.Instruction->use_empty()) {
        continue;
      }
      llvm::Value *localInteger = alignedIntegerForOffset(
          address.Offset, address.Instruction->getType());
      address.Instruction->replaceAllUsesWith(localInteger);
      ++alignedRewritten;
    }
    for (const AlignedStackFrameAddressValue &address :
         alignedPointerAddresses) {
      if (address.Instruction->getParent() != nullptr &&
          address.Instruction->use_empty()) {
        llvm::RecursivelyDeleteTriviallyDeadInstructions(address.Instruction);
      }
    }
    for (const AlignedStackFrameAddressValue &address :
         alignedIntegerAddresses) {
      if (address.Instruction->getParent() != nullptr &&
          address.Instruction->use_empty()) {
        llvm::RecursivelyDeleteTriviallyDeadInstructions(address.Instruction);
      }
    }
    if (alignedRewritten == 0) {
      if (alignedStorage->use_empty()) {
        alignedStorage->eraseFromParent();
      }
    } else {
      attachNativeFrameKeepAlive(function, *alignedStorage);
      rewrittenTotal += alignedRewritten;
      llvm::Type *callsiteOffsetType =
          llvm::Type::getInt64Ty(function.getContext());
      for (const auto &[call, frameOffset] : alignedCallsiteSpOffsets) {
        llvm::Metadata *fields[] = {
            llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
                callsiteOffsetType, frameOffset)),
            llvm::MDString::get(function.getContext(), "aligned")};
        call->setMetadata("notdec.callsite_sp_offset",
                          llvm::MDNode::get(function.getContext(), fields));
      }
    }
  }

  if (enableWin64ShadowSpace && !win64ShadowSkip &&
      (!shadowPointerAddresses.empty() || !shadowIntegerAddresses.empty())) {
    ShadowSpaceAllocas existingShadow = findShadowSpaceAllocas(function);
    bool shadowLayoutOk = !existingShadow.Ambiguous;
    if (shadowLayoutOk && existingShadow.Whole != nullptr &&
        !existingShadow.Buckets.empty()) {
      shadowLayoutOk = false;
    }
    if (shadowLayoutOk && existingShadow.Whole != nullptr) {
      std::optional<uint64_t> size =
          byteArrayAllocaSize(*existingShadow.Whole);
      if (!size || *size != 32) {
        shadowLayoutOk = false;
      }
    }
    if (shadowLayoutOk && !existingShadow.Buckets.empty() &&
        win64ShadowCrossBucket) {
      // Existing split shadow allocas cannot be coalesced into one [32 x i8]
      // object without rewriting old accesses; stay conservative instead of
      // creating a second non-aliasing object for the same bytes.
      shadowLayoutOk = false;
    }
    if (shadowLayoutOk) {
      for (const auto &[base, alloca] : existingShadow.Buckets) {
        (void)base;
        std::optional<uint64_t> size = byteArrayAllocaSize(*alloca);
        if (!size || *size != 8) {
          shadowLayoutOk = false;
          break;
        }
      }
    }
    if (shadowLayoutOk) {
      bool wholeMode =
          existingShadow.Whole != nullptr || win64ShadowCrossBucket;
      llvm::Type *byteType = llvm::Type::getInt8Ty(function.getContext());
      std::vector<llvm::AllocaInst *> newlyCreatedShadowAllocas;
      auto createShadowAlloca = [&](llvm::StringRef name,
                                    uint64_t size) -> llvm::AllocaInst * {
        llvm::IRBuilder<> entryBuilder(&function.getEntryBlock(),
                                       function.getEntryBlock().begin());
        auto *alloca = entryBuilder.CreateAlloca(
            llvm::ArrayType::get(byteType, size), nullptr, name);
        alloca->setAlignment(llvm::Align(8));
        newlyCreatedShadowAllocas.push_back(alloca);
        return alloca;
      };
      std::map<llvm::AllocaInst *, std::pair<int64_t, uint64_t>> chunkRanges;
      if (wholeMode) {
        llvm::AllocaInst *alloca = existingShadow.Whole;
        if (alloca == nullptr) {
          alloca = createShadowAlloca("notdec_stack.shadow", 32);
        }
        chunkRanges[alloca] = {8, 32};
      } else {
        for (int64_t base : win64ShadowBuckets) {
          llvm::AllocaInst *alloca = nullptr;
          auto existingIt = existingShadow.Buckets.find(base);
          if (existingIt != existingShadow.Buckets.end()) {
            alloca = existingIt->second;
          } else {
            alloca = createShadowAlloca(
                "notdec_stack.shadow." + std::to_string(base), 8);
          }
          chunkRanges[alloca] = {base, 8};
        }
      }
      if (chunkRanges.empty()) {
        shadowLayoutOk = false;
      } else {
        llvm::Instruction *insertBefore = nullptr;
        for (llvm::Instruction &instruction : function.getEntryBlock()) {
          if (llvm::isa<llvm::AllocaInst>(&instruction) ||
              llvm::isa<llvm::PHINode>(&instruction)) {
            continue;
          }
          insertBefore = &instruction;
          break;
        }
        llvm::BasicBlock &entry = function.getEntryBlock();
        llvm::IRBuilder<> shadowBuilder(
            &entry, insertBefore != nullptr
                        ? insertBefore->getIterator()
                        : entry.getTerminator()->getIterator());
        auto chunkForOffset = [&](int64_t offset)
            -> std::pair<llvm::AllocaInst *, int64_t> {
          for (const auto &[alloca, range] : chunkRanges) {
            int64_t begin = range.first;
            uint64_t size = range.second;
            if (offset >= begin &&
                offset < begin + static_cast<int64_t>(size)) {
              return {alloca, begin};
            }
          }
          return {nullptr, 0};
        };
        std::map<int64_t, llvm::Value *> shadowPointers;
        std::map<std::pair<int64_t, llvm::Type *>, llvm::Value *>
            shadowIntegers;
        auto shadowPointerForOffset = [&](int64_t offset) -> llvm::Value * {
          auto found = shadowPointers.find(offset);
          if (found != shadowPointers.end()) {
            return found->second;
          }
          auto [alloca, base] = chunkForOffset(offset);
          if (alloca == nullptr) {
            return nullptr;
          }
          llvm::Value *pointer = createStackFramePointer(
              shadowBuilder, *alloca, base, offset,
              "notdec_stack.shadow.ptr");
          shadowPointers[offset] = pointer;
          return pointer;
        };
        auto shadowIntegerForOffset = [&](int64_t offset,
                                          llvm::Type *integerType)
            -> llvm::Value * {
          auto key = std::make_pair(offset, integerType);
          auto found = shadowIntegers.find(key);
          if (found != shadowIntegers.end()) {
            return found->second;
          }
          llvm::Value *pointer = shadowPointerForOffset(offset);
          if (pointer == nullptr) {
            return nullptr;
          }
          llvm::Value *integer = shadowBuilder.CreatePtrToInt(
              pointer, integerType, "notdec_stack.shadow.int");
          shadowIntegers[key] = integer;
          return integer;
        };
        uint64_t shadowRewritten = 0;
        for (const StackFrameAddressValue &address :
             shadowPointerAddresses) {
          if (address.Instruction->getParent() == nullptr) {
            continue;
          }
          llvm::Value *localPointer =
              shadowPointerForOffset(address.Offset);
          if (localPointer == nullptr) {
            continue;
          }
          address.Instruction->replaceAllUsesWith(localPointer);
          ++shadowRewritten;
        }
        for (const StackFrameAddressValue &address :
             shadowIntegerAddresses) {
          if (address.Instruction->getParent() == nullptr ||
              address.Instruction->use_empty()) {
            continue;
          }
          llvm::Value *localInteger = shadowIntegerForOffset(
              address.Offset, address.Instruction->getType());
          if (localInteger == nullptr) {
            continue;
          }
          address.Instruction->replaceAllUsesWith(localInteger);
          ++shadowRewritten;
        }
        for (const StackFrameAddressValue &address :
             shadowPointerAddresses) {
          if (address.Instruction->getParent() != nullptr &&
              address.Instruction->use_empty()) {
            llvm::RecursivelyDeleteTriviallyDeadInstructions(
                address.Instruction);
          }
        }
        for (const StackFrameAddressValue &address :
             shadowIntegerAddresses) {
          if (address.Instruction->getParent() != nullptr &&
              address.Instruction->use_empty()) {
            llvm::RecursivelyDeleteTriviallyDeadInstructions(
                address.Instruction);
          }
        }
        for (llvm::AllocaInst *created : newlyCreatedShadowAllocas) {
          if (created->getParent() != nullptr && created->use_empty()) {
            created->eraseFromParent();
          }
        }
        if (shadowRewritten != 0) {
          for (const auto &[alloca, range] : chunkRanges) {
            (void)range;
            if (alloca->getParent() != nullptr) {
              attachNativeFrameKeepAlive(function, *alloca);
            }
          }
          rewrittenTotal += shadowRewritten;
        }
      }
    }
  }

  if (preExistingStorage != nullptr) {
    for (const StackFrameAddressValue &candidate : sentinelAddresses) {
      llvm::Instruction *instruction = candidate.Instruction;
      if (instruction->getParent() == nullptr || instruction->use_empty()) {
        continue;
      }
      uint64_t byteOffset =
          static_cast<uint64_t>(candidate.Offset - existingFrame.FrameLow);
      llvm::IRBuilder<> builder(instruction->getParent(),
                                instruction->getIterator());
      llvm::Type *indexType =
          layout.getIndexType(preExistingStorage->getType());
      llvm::Value *offsetValue =
          llvm::ConstantInt::get(indexType, byteOffset);
      auto *i8Ty = llvm::Type::getInt8Ty(function.getContext());
      llvm::Value *sentinelPtr = builder.CreateGEP(
          i8Ty, preExistingStorage, offsetValue,
          "notdec_stack.native.sentinel.ptr");
      llvm::Value *sentinelInt = builder.CreatePtrToInt(
          sentinelPtr, instruction->getType(),
          "notdec_stack.native.sentinel.int");
      instruction->replaceAllUsesWith(sentinelInt);
      ++rewrittenTotal;
      if (instruction->getParent() != nullptr && instruction->use_empty()) {
        llvm::RecursivelyDeleteTriviallyDeadInstructions(instruction);
      }
    }
  }

  if (rewrittenTotal == 0) {
    if (changed) {
      summary.AccessesRewritten += 1;
      return true;
    }
    return false;
  }
  summary.AccessesRewritten += rewrittenTotal;
  return true;
}

void eraseInstructionOnly(llvm::Instruction &inst) { inst.eraseFromParent(); }

bool stackAllocaPointer(llvm::Value *value) {
  value = value->stripPointerCasts();
  auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value);
  if (alloca != nullptr) {
    return alloca->hasName() &&
           isNativeStackAllocaName(alloca->getName());
  }
  auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(value);
  return gep != nullptr && stackAllocaPointer(gep->getPointerOperand());
}

llvm::AllocaInst *stackAllocaBase(llvm::Value *value) {
  value = value->stripPointerCasts();
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
    if (alloca->hasName() &&
        isNativeStackAllocaName(alloca->getName())) {
      return alloca;
    }
    return nullptr;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(value)) {
    return stackAllocaBase(gep->getPointerOperand());
  }
  return nullptr;
}

// 把栈帧访问指针折成相对 alloca 的常量字节偏移。只有整条 GEP 链都是常量
// 偏移时才成功；解析不出来时调用方必须保守处理（见下面 store/load 重叠）。
bool stackAllocaConstantOffset(llvm::Value *pointer,
                               const llvm::AllocaInst *base,
                               int64_t &offset) {
  const llvm::DataLayout &layout = base->getModule()->getDataLayout();
  int64_t accumulated = 0;
  llvm::Value *current = pointer->stripPointerCasts();
  for (unsigned depth = 0; depth < 16; ++depth) {
    if (current == base) {
      offset = accumulated;
      return true;
    }
    auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(current);
    if (gep == nullptr) {
      return false;
    }
    llvm::APInt byteOffset(layout.getIndexTypeSizeInBits(gep->getType()), 0);
    if (!gep->accumulateConstantOffset(layout, byteOffset)) {
      return false;
    }
    std::optional<int64_t> signedOffset = byteOffset.trySExtValue();
    if (!signedOffset) {
      return false;
    }
    int64_t next = 0;
    if (__builtin_add_overflow(accumulated, *signedOffset, &next)) {
      return false;
    }
    accumulated = next;
    current = gep->getPointerOperand()->stripPointerCasts();
  }
  return false;
}

// Strip only pointer-preserving cast instructions.  Unlike stripPointerCasts()
// this deliberately does not walk through GEPs, so a [RSP_entry + 8] argument
// slot can never be mistaken for [RSP_entry + 0].
llvm::Value *stripPointerCastInstructions(llvm::Value *value) {
  while (value != nullptr) {
    if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(value)) {
      value = cast->getOperand(0);
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(value)) {
      value = cast->getOperand(0);
      continue;
    }
    break;
  }
  return value;
}

bool storeWritesStackPointerRegister(const llvm::StoreInst &store,
                                     llvm::StringRef stackPointerRegister) {
  if (isRegisterAccess(store, stackPointerRegister)) {
    return true;
  }
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      store.getPointerOperand()->stripPointerCasts());
  return global != nullptr && global->hasMetadata("notdec.register") &&
         registerName(*global) == stackPointerRegister;
}

bool isNativeFrameKeepCallInstruction(const llvm::Instruction &instruction) {
  const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
  return call != nullptr && isNativeFrameKeepCall(*call);
}

// A store into the entry block between the entry-SP load and the return
// address load is only harmless when it provably cannot touch
// [RSP_entry + 0].  Register stores and stack alloca slots outside the aligned
// frame's top save slot are local; everything else is treated as aliasing.
bool storeMayCoverEntryReturnAddressSlot(
    llvm::StoreInst &store, const llvm::AllocaInst &alignedAlloca,
    uint64_t frameBytes, uint64_t ptrSize, const llvm::DataLayout &layout) {
  llvm::Value *pointer = store.getPointerOperand()->stripPointerCasts();
  if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(pointer)) {
    return !global->hasMetadata("notdec.register");
  }
  if (auto *otherAlloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(
          llvm::getUnderlyingObject(store.getPointerOperand()))) {
    if (otherAlloca != &alignedAlloca) {
      // Independent LLVM local objects (for example the stack_params.local
      // buffer inserted by rewriteStackParamLoads and its constant GEP
      // initialization stores) are disjoint from the aligned frame's
      // [RSP_entry + 0] slot.
      return false;
    }
  }
  llvm::AllocaInst *base = stackAllocaBase(store.getPointerOperand());
  if (base == nullptr) {
    return true;
  }
  int64_t offset = 0;
  if (!stackAllocaConstantOffset(store.getPointerOperand(), base, offset) ||
      offset < 0) {
    return true;
  }
  if (base != &alignedAlloca) {
    // Native/shadow frames are modeled as disjoint local objects relative to
    // the aligned frame's top return-address slot.
    return false;
  }
  llvm::TypeSize storeSize =
      layout.getTypeStoreSize(store.getValueOperand()->getType());
  if (storeSize.isScalable()) {
    return true;
  }
  uint64_t bytes = storeSize.getFixedValue();
  if (bytes == 0) {
    return false;
  }
  uint64_t unsignedOffset = static_cast<uint64_t>(offset);
  if (unsignedOffset >= frameBytes) {
    return true;
  }
  if (bytes > std::numeric_limits<uint64_t>::max() - unsignedOffset) {
    return true;
  }
  uint64_t topOffset = frameBytes - ptrSize;
  return unsignedOffset + bytes > topOffset;
}

bool storeWritesAlignedFrameTopSlot(
    llvm::StoreInst &store, const llvm::AllocaInst &alignedAlloca,
    uint64_t frameBytes, uint64_t ptrSize, const llvm::DataLayout &layout) {
  if (stackAllocaBase(store.getPointerOperand()) != &alignedAlloca) {
    return false;
  }
  int64_t offset = 0;
  if (!stackAllocaConstantOffset(store.getPointerOperand(), &alignedAlloca,
                                 offset) ||
      offset < 0) {
    return true;
  }
  uint64_t unsignedOffset = static_cast<uint64_t>(offset);
  if (unsignedOffset >= frameBytes) {
    return true;
  }
  llvm::TypeSize storeSize =
      layout.getTypeStoreSize(store.getValueOperand()->getType());
  if (storeSize.isScalable()) {
    return true;
  }
  uint64_t bytes = storeSize.getFixedValue();
  if (bytes == 0) {
    return false;
  }
  if (bytes > std::numeric_limits<uint64_t>::max() - unsignedOffset) {
    return true;
  }
  uint64_t topOffset = frameBytes - ptrSize;
  return unsignedOffset + bytes > topOffset;
}

// The aligned frame's top pointer-width slot holds a copy of the entry return
// address for DWARF/unwinders.  Any pointer that directly escapes the whole
// frame (offset 0), points at/above that top slot, is immediately adjacent to
// it, or is derived through a dynamic GEP straight from the frame could
// expose/overwrite it; reject the optimization accordingly.  Escaping a lower
// local buffer (0 < offset <= topOffset - ptrSize, e.g. the offset-80 local
// array in FUN_29c9e0) is tolerated, including its own dynamic GEP / ptrtoint /
// call-argument uses, and native_frame.keep is not an escape.
bool alignedFrameHasNoTopSlotEscape(llvm::AllocaInst &alloca,
                                    uint64_t frameBytes, uint64_t ptrSize,
                                    const llvm::DataLayout &layout) {
  const uint64_t topOffset = frameBytes - ptrSize;
  const unsigned indexBits = layout.getIndexTypeSizeInBits(alloca.getType());
  struct WorkItem {
    llvm::Value *Pointer = nullptr;
    int64_t Offset = 0;
  };
  std::vector<WorkItem> worklist;
  worklist.push_back({&alloca, 0});
  llvm::SmallPtrSet<llvm::Value *, 32> visited;
  // A pointer derived at 0 < offset <= topOffset - ptrSize points into a
  // low-offset local object (for example the offset-80 local array in
  // FUN_29c9e0).  Operations on such objects are local array operations even
  // when they dynamically index, convert to an integer, or pass the pointer as
  // a call argument.  Offsets outside this region (whole frame, negative,
  // immediately adjacent to the top slot, or at/above it) still reject any
  // escape because it could expose or overwrite the saved return address.
  auto isLowLocalOffset = [&](int64_t offset) {
    if (offset <= 0 || topOffset < ptrSize) {
      return false;
    }
    return static_cast<uint64_t>(offset) <= topOffset - ptrSize;
  };
  while (!worklist.empty()) {
    WorkItem item = worklist.back();
    worklist.pop_back();
    if (!visited.insert(item.Pointer).second) {
      continue;
    }
    for (llvm::User *user : item.Pointer->users()) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != item.Pointer) {
          return false;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getValueOperand() == item.Pointer &&
            !isLowLocalOffset(item.Offset)) {
          return false;
        }
        if (store->getPointerOperand() == item.Pointer ||
            store->getValueOperand() == item.Pointer) {
          continue;
        }
        return false;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        if (gep->getPointerOperand() != item.Pointer) {
          return false;
        }
        llvm::APInt delta(indexBits, 0);
        if (!gep->accumulateConstantOffset(layout, delta)) {
          if (isLowLocalOffset(item.Offset)) {
            continue;
          }
          return false;
        }
        std::optional<int64_t> signedDelta = delta.trySExtValue();
        if (!signedDelta) {
          return false;
        }
        int64_t nextOffset = 0;
        if (__builtin_add_overflow(item.Offset, *signedDelta, &nextOffset)) {
          return false;
        }
        worklist.push_back({gep, nextOffset});
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        if (cast->getOperand(0) != item.Pointer) {
          return false;
        }
        worklist.push_back({cast, item.Offset});
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
        if (cast->getOperand(0) != item.Pointer) {
          return false;
        }
        worklist.push_back({cast, item.Offset});
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        if (isNativeFrameKeepCall(*call) &&
            call->getCalledOperand() != item.Pointer) {
          continue;
        }
        if (!isLowLocalOffset(item.Offset)) {
          return false;
        }
        continue;
      }
      if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
        if (ptrToInt->getOperand(0) != item.Pointer ||
            !isLowLocalOffset(item.Offset)) {
          return false;
        }
        continue;
      }
      return false;
    }
  }
  return true;
}

// Match the DRAP prologue return-address save GCC/Clang emits for an AVX
// 32/64-byte aligned frame: load [RSP_entry + 0], then store that value into
// the top pointer-width slot of notdec_stack.aligned for DWARF/unwinders.  The
// function body never reads that slot, so it may be dropped even when the
// escaped frame keeps its other content stores.  Every guard below is strict:
// any deviation abandons the match.
bool isAlignedFramePrologueReturnAddressSave(
    const llvm::StoreInst &store, const llvm::AllocaInst &alloca,
    llvm::StringRef stackPointerRegister, const llvm::DataLayout &layout) {
  llvm::StoreInst &mutableStore = const_cast<llvm::StoreInst &>(store);
  llvm::AllocaInst &mutableAlloca = const_cast<llvm::AllocaInst &>(alloca);
  if (stackPointerRegister.empty() ||
      !isNativeStackAlloca(mutableAlloca, /*includeAligned=*/true,
                           /*includeShadow=*/false) ||
      isNativeStackAlloca(mutableAlloca, /*includeAligned=*/false,
                          /*includeShadow=*/false)) {
    return false;
  }
  llvm::Function *function = mutableStore.getFunction();
  if (function == nullptr || function->isDeclaration() ||
      mutableStore.getParent() == nullptr ||
      mutableStore.getParent() != &function->getEntryBlock() ||
      mutableStore.isVolatile() || mutableStore.isAtomic()) {
    return false;
  }
  std::optional<uint64_t> frameBytesOpt = byteArrayAllocaSize(mutableAlloca);
  if (!frameBytesOpt) {
    return false;
  }
  uint64_t frameBytes = *frameBytesOpt;
  unsigned ptrSize = layout.getPointerSize();
  if ((ptrSize != 4 && ptrSize != 8) || frameBytes < ptrSize) {
    return false;
  }
  llvm::Type *valueType = mutableStore.getValueOperand()->getType();
  if (!valueType->isIntegerTy()) {
    return false;
  }
  llvm::TypeSize valueStoreSize = layout.getTypeStoreSize(valueType);
  if (valueStoreSize.isScalable() ||
      valueStoreSize.getFixedValue() != ptrSize) {
    return false;
  }
  int64_t storeOffset = 0;
  if (!stackAllocaConstantOffset(mutableStore.getPointerOperand(), &alloca,
                                 storeOffset) ||
      storeOffset < 0 ||
      static_cast<uint64_t>(storeOffset) != frameBytes - ptrSize) {
    return false;
  }
  llvm::Value *storePointer = mutableStore.getPointerOperand();
  if (auto *storeGep = llvm::dyn_cast<llvm::GetElementPtrInst>(
          storePointer->stripPointerCasts())) {
    for (llvm::User *user : storeGep->users()) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand()->stripPointerCasts() == storeGep) {
          continue;
        }
        return false;
      }
      if (auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (otherStore->getPointerOperand()->stripPointerCasts() == storeGep &&
            otherStore->getValueOperand() != storeGep) {
          continue;
        }
        return false;
      }
      return false;
    }
  }
  auto *retLoad =
      llvm::dyn_cast<llvm::LoadInst>(mutableStore.getValueOperand());
  if (retLoad == nullptr || retLoad->isVolatile() || retLoad->isAtomic() ||
      retLoad->getParent() != mutableStore.getParent() ||
      !retLoad->hasOneUse() || retLoad->user_back() != &mutableStore) {
    return false;
  }
  if (!retLoad->getType()->isIntegerTy()) {
    return false;
  }
  llvm::TypeSize retLoadSize = layout.getTypeStoreSize(retLoad->getType());
  if (retLoadSize.isScalable() || retLoadSize.getFixedValue() != ptrSize) {
    return false;
  }
  llvm::Value *retPointer =
      stripPointerCastInstructions(retLoad->getPointerOperand());
  auto *intToPtr = llvm::dyn_cast_or_null<llvm::IntToPtrInst>(retPointer);
  if (intToPtr == nullptr) {
    return false;
  }
  auto *spLoad = llvm::dyn_cast<llvm::LoadInst>(intToPtr->getOperand(0));
  if (spLoad == nullptr || spLoad->isVolatile() || spLoad->isAtomic() ||
      spLoad->getParent() != &function->getEntryBlock()) {
    return false;
  }
  if (!spLoad->getType()->isIntegerTy()) {
    return false;
  }
  llvm::TypeSize spLoadSize = layout.getTypeStoreSize(spLoad->getType());
  if (spLoadSize.isScalable() || spLoadSize.getFixedValue() != ptrSize) {
    return false;
  }
  auto *spGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
      spLoad->getPointerOperand()->stripPointerCasts());
  if (spGlobal == nullptr || !spGlobal->hasMetadata("notdec.register") ||
      registerName(*spGlobal) != stackPointerRegister) {
    return false;
  }
  bool sawSpLoad = false;
  bool sawRetLoad = false;
  for (llvm::Instruction &inst : *mutableStore.getParent()) {
    if (&inst == &mutableStore) {
      break;
    }
    if (&inst == spLoad) {
      if (sawSpLoad) {
        return false;
      }
      sawSpLoad = true;
      continue;
    }
    if (&inst == retLoad) {
      if (!sawSpLoad || sawRetLoad) {
        return false;
      }
      sawRetLoad = true;
      continue;
    }
    if (!sawSpLoad) {
      if (llvm::isa<llvm::CallBase>(&inst) &&
          !isNativeFrameKeepCallInstruction(inst)) {
        return false;
      }
      if (llvm::isa<llvm::AtomicRMWInst>(&inst) ||
          llvm::isa<llvm::AtomicCmpXchgInst>(&inst)) {
        return false;
      }
      if (auto *write = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (storeWritesStackPointerRegister(*write, stackPointerRegister) ||
            storeMayCoverEntryReturnAddressSlot(*write, mutableAlloca,
                                                frameBytes, ptrSize, layout)) {
          return false;
        }
      }
      continue;
    }
    if (!sawRetLoad) {
      if (llvm::isa<llvm::CallBase>(&inst) &&
          !isNativeFrameKeepCallInstruction(inst)) {
        return false;
      }
      if (llvm::isa<llvm::AtomicRMWInst>(&inst) ||
          llvm::isa<llvm::AtomicCmpXchgInst>(&inst)) {
        return false;
      }
      if (auto *write = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (storeWritesStackPointerRegister(*write, stackPointerRegister) ||
            storeMayCoverEntryReturnAddressSlot(*write, mutableAlloca,
                                                frameBytes, ptrSize, layout)) {
          return false;
        }
      }
      continue;
    }
    if (llvm::isa<llvm::CallBase>(&inst) &&
        !isNativeFrameKeepCallInstruction(inst)) {
      return false;
    }
    if (llvm::isa<llvm::AtomicRMWInst>(&inst) ||
        llvm::isa<llvm::AtomicCmpXchgInst>(&inst)) {
      return false;
    }
    if (auto *write = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (storeWritesAlignedFrameTopSlot(*write, mutableAlloca, frameBytes,
                                         ptrSize, layout)) {
        return false;
      }
    }
  }
  if (!sawSpLoad || !sawRetLoad) {
    return false;
  }
  return alignedFrameHasNoTopSlotEscape(mutableAlloca, frameBytes, ptrSize,
                                        layout);
}

bool constantCarriesFunctionAddress(llvm::Constant *constant) {
  if (constant == nullptr) {
    return false;
  }
  if (auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(constant)) {
    if (expression->getOpcode() == llvm::Instruction::PtrToInt &&
        expression->getNumOperands() == 1 &&
        llvm::isa<llvm::Function>(expression->getOperand(0))) {
      return true;
    }
    for (const llvm::Use &operand : expression->operands()) {
      if (constantCarriesFunctionAddress(
              llvm::dyn_cast<llvm::Constant>(operand.get()))) {
        return true;
      }
    }
  }
  return false;
}

// Register state that only lives in the register model: entry-state reads, call
// clobbers, partial reads, and the bit manipulation that rebuilds them.  Such a
// value is a spill when stored into the frame, not frame content, so it keeps
// the plain "dead unless locally loaded" rule even in an escaped frame.
// Anything else (function addresses, memory loads, arguments, real call
// results) is observable by a callee and must be kept.
bool valueIsRegisterSpill(llvm::Value *value, unsigned depth = 0) {
  if (value == nullptr || depth > 8) {
    return false;
  }
  if (llvm::isa<llvm::Argument>(value)) {
    return false;
  }
  if (auto *constant = llvm::dyn_cast<llvm::Constant>(value)) {
    return false;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    return global != nullptr && global->hasMetadata("notdec.register");
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr) {
      return false;
    }
    llvm::StringRef name = callee->getName();
    // 未建模 Sleigh userop 的占位调用是真正的运算结果（例如 packsswb），
    // 不是寄存器保存链；把它当 spill 会让逃逸帧里的内容 store 被误删。
    if (name.starts_with("notdec.register.userop.")) {
      return false;
    }
    return name.starts_with("notdec.register.") ||
           name.starts_with("notdec.reg.") ||
           name.starts_with("notdec.partial_read.") ||
           name.starts_with("notdec.partial_write.") ||
           name.starts_with("notdec.unknown.");
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    bool sawRegister = false;
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (llvm::isa<llvm::Constant>(incoming)) {
        continue;
      }
      if (!valueIsRegisterSpill(incoming, depth + 1)) {
        return false;
      }
      sawRegister = true;
    }
    return sawRegister;
  }
  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return false;
  }
  switch (op->getOpcode()) {
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub:
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
  case llvm::Instruction::AShr:
  case llvm::Instruction::Select:
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::Trunc:
  case llvm::Instruction::BitCast:
  case llvm::Instruction::GetElementPtr: {
    bool sawRegister = false;
    for (const llvm::Use &operand : op->operands()) {
      auto *constant = llvm::dyn_cast<llvm::Constant>(operand.get());
      if (constant != nullptr) {
        if (constantCarriesFunctionAddress(constant)) {
          return false;
        }
        continue;
      }
      if (!valueIsRegisterSpill(operand.get(), depth + 1)) {
        return false;
      }
      sawRegister = true;
    }
    return sawRegister;
  }
  default:
    return false;
  }
}

// A native frame whose address is used for anything other than memory accesses
// and pointer arithmetic can be read or written by a callee, so none of its
// stores are provably dead.  The escape set is object (alloca) level: passing
// one field of the frame by pointer makes the whole object address-taken.
std::set<llvm::AllocaInst *>
collectEscapedStackAllocas(llvm::Function &function) {
  std::set<llvm::AllocaInst *> escaped;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    for (llvm::Use &operand : inst.operands()) {
      llvm::Value *value = operand.get();
      llvm::AllocaInst *alloca = stackAllocaBase(value);
      if (alloca == nullptr) {
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getPointerOperand() == value) {
          continue;
        }
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand() == value) {
          continue;
        }
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
        if (gep->getPointerOperand() == value) {
          continue;
        }
      }
      // Only pointer-preserving casts stay inside the object.  PtrToIntInst is
      // also a CastInst, and converting the frame address to an integer is a
      // real escape (it may be handed to a callee or stored).
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(&inst)) {
        if (cast->getOperand(0) == value) {
          continue;
        }
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(&inst)) {
        if (cast->getOperand(0) == value) {
          continue;
        }
      }
      escaped.insert(alloca);
    }
  }
  return escaped;
}

bool stackAllocaStoreIsLoaded(llvm::StoreInst &store,
                              const std::vector<llvm::LoadInst *> &loads) {
  llvm::AllocaInst *storeBase = stackAllocaBase(store.getPointerOperand());
  if (storeBase == nullptr) {
    // 认不出基底时不能证明 store 是死的；保留它。
    return true;
  }
  const llvm::DataLayout &layout = storeBase->getModule()->getDataLayout();
  int64_t storeOffset = 0;
  if (!stackAllocaConstantOffset(store.getPointerOperand(), storeBase,
                                 storeOffset)) {
    return true;
  }
  llvm::TypeSize storeTypeSize =
      layout.getTypeStoreSize(store.getValueOperand()->getType());
  if (storeTypeSize.isScalable()) {
    return true;
  }
  uint64_t storeSize = storeTypeSize.getFixedValue();
  for (llvm::LoadInst *load : loads) {
    if (stackAllocaBase(load->getPointerOperand()) != storeBase) {
      continue;
    }
    int64_t loadOffset = 0;
    if (!stackAllocaConstantOffset(load->getPointerOperand(), storeBase,
                                   loadOffset)) {
      // 同一对象上有无法折算的 load：不能证明这条 store 没被读。
      return true;
    }
    llvm::TypeSize loadTypeSize = layout.getTypeStoreSize(load->getType());
    if (loadTypeSize.isScalable()) {
      return true;
    }
    uint64_t loadSize = loadTypeSize.getFixedValue();
    // 字节区间重叠即算被读。`packsswb` 的 16 字节向量 store 会被
    // `testb $1,-0xd(%rsp)` 这类 1 字节窄 load 读取，指针 SSA 值不同但
    // 对象/偏移区间重叠；只比较指针身份会误删 store，留下 undef load。
    if (nativeByteRangesOverlap(storeOffset, storeSize, loadOffset,
                                loadSize)) {
      return true;
    }
  }
  return false;
}

void cleanupStackAllocaAccesses(llvm::Function &function,
                                llvm::StringRef stackPointerRegister,
                                NativeStackFrameCleanupSummary &summary) {
  if (function.getParent() == nullptr) {
    return;
  }
  const llvm::DataLayout &layout =
      function.getParent()->getDataLayout();
  const std::set<llvm::AllocaInst *> escaped = collectEscapedStackAllocas(function);
  summary.EscapedStackObjects += escaped.size();
  bool changed = true;
  while (changed) {
    changed = false;
    std::vector<llvm::LoadInst *> stackLoads;
    std::vector<llvm::StoreInst *> stackStores;
    std::vector<llvm::AllocaInst *> stackAllocas;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
        if (alloca->hasName() &&
            isNativeStackAllocaName(alloca->getName())) {
          stackAllocas.push_back(alloca);
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (stackAllocaPointer(load->getPointerOperand())) {
          stackLoads.push_back(load);
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (stackAllocaPointer(store->getPointerOperand())) {
          stackStores.push_back(store);
        }
      }
    }

    for (llvm::LoadInst *load : stackLoads) {
      if (load->getParent() != nullptr && load->use_empty() &&
          !load->isVolatile() && !load->isAtomic()) {
        eraseInstructionOnly(*load);
        ++summary.StackAllocaLoadsRemoved;
        changed = true;
      }
    }
    if (changed) {
      continue;
    }

    stackLoads.clear();
    stackStores.clear();
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (stackAllocaPointer(load->getPointerOperand())) {
          stackLoads.push_back(load);
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (stackAllocaPointer(store->getPointerOperand())) {
          stackStores.push_back(store);
        }
      }
    }
    for (llvm::StoreInst *store : stackStores) {
      // An escaped frame can be read by a callee, so its content stores are
      // never dead.  Pure register spills keep the plain liveness rule: they
      // are caller/callee register bookkeeping, not frame content.  The DRAP
      // prologue return-address save into the aligned frame's top slot is also
      // compiler bookkeeping for DWARF/unwinders and may be dropped even when
      // a lower local buffer in the same escaped frame is address-taken.
      llvm::AllocaInst *alloca = stackAllocaBase(store->getPointerOperand());
      llvm::LoadInst *retLoad = nullptr;
      if (alloca != nullptr && escaped.count(alloca) != 0 &&
          !valueIsRegisterSpill(store->getValueOperand())) {
        if (!isAlignedFramePrologueReturnAddressSave(
                *store, *alloca, stackPointerRegister, layout)) {
          ++summary.EscapedFrameStoresKept;
          continue;
        }
        if (stackAllocaStoreIsLoaded(*store, stackLoads)) {
          ++summary.EscapedFrameStoresKept;
          continue;
        }
        retLoad = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
      }
      if (store->getParent() != nullptr && !store->isVolatile() &&
          !store->isAtomic() && !stackAllocaStoreIsLoaded(*store, stackLoads)) {
        eraseInstructionOnly(*store);
        ++summary.StackAllocaStoresRemoved;
        changed = true;
        if (retLoad != nullptr && retLoad->getParent() != nullptr &&
            retLoad->use_empty() && !retLoad->isVolatile() &&
            !retLoad->isAtomic()) {
          llvm::Value *pointer = retLoad->getPointerOperand();
          eraseInstructionOnly(*retLoad);
          while (pointer != nullptr) {
            if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(pointer)) {
              if (!cast->use_empty()) {
                break;
              }
              llvm::Value *operand = cast->getOperand(0);
              eraseInstructionOnly(*cast);
              pointer = operand;
              continue;
            }
            if (auto *cast =
                    llvm::dyn_cast<llvm::AddrSpaceCastInst>(pointer)) {
              if (!cast->use_empty()) {
                break;
              }
              llvm::Value *operand = cast->getOperand(0);
              eraseInstructionOnly(*cast);
              pointer = operand;
              continue;
            }
            break;
          }
          if (auto *intToPtr =
                  llvm::dyn_cast_or_null<llvm::IntToPtrInst>(pointer)) {
            if (intToPtr->getParent() != nullptr &&
                intToPtr->use_empty()) {
              eraseInstructionOnly(*intToPtr);
            }
          }
        }
      }
    }

    for (llvm::AllocaInst *alloca : stackAllocas) {
      if (alloca->getParent() != nullptr && alloca->use_empty()) {
        alloca->eraseFromParent();
        ++summary.StackAllocasRemoved;
        changed = true;
      }
    }
  }
}

struct NativeSlotAccess {
  llvm::Instruction *Access = nullptr;
  llvm::Type *Type = nullptr;
  int64_t Offset = 0;
  uint64_t Size = 0;
};

bool recordNativeSlotAccess(llvm::Instruction *access, llvm::Type *type,
                            int64_t offset, uint64_t frameBytes,
                            const llvm::DataLayout &layout,
                            std::vector<NativeSlotAccess> &accesses) {
  if (offset < 0 || type == nullptr || !type->isSized()) {
    return false;
  }
  llvm::TypeSize size = layout.getTypeStoreSize(type);
  if (size.isScalable()) {
    return false;
  }
  uint64_t bytes = size.getFixedValue();
  if (bytes == 0) {
    return false;
  }
  uint64_t unsignedOffset = static_cast<uint64_t>(offset);
  if (unsignedOffset > frameBytes || bytes > frameBytes - unsignedOffset) {
    return false;
  }
  accesses.push_back({access, type, offset, bytes});
  return true;
}

// 严格判定一个扁平 native frame 是否完全不逃逸，并收集其全部常量偏移
// load/store。只允许穿透保持同一地址空间的无副作用地址派生链（bitcast/GEP/
// ptrtoint/inttoptr/zext/trunc 以及与常量做 add/sub/or）；任何跨地址空间
// 派生（AddrSpaceCastInst 或指向其他 AS 的指针/整数转换与访存）都直接拒绝，
// 其余任何 use（普通 call/invoke、phi/select、ret、memcpy/memset 或无法精确
// 解析到当前帧常量字节偏移的访问）都会让整帧判为逃逸并放弃拆分。
bool collectNonEscapingFrameSlotAccesses(
    llvm::AllocaInst &alloca, uint64_t frameBytes,
    const llvm::DataLayout &layout,
    std::vector<NativeSlotAccess> &accesses,
    std::vector<llvm::Instruction *> &derivedAddressInsts) {
  llvm::SmallVector<llvm::Value *, 16> worklist{&alloca};
  llvm::SmallPtrSet<llvm::Value *, 32> visited;
  llvm::SmallPtrSet<llvm::Instruction *, 32> recordedDerived;
  auto recordDerived = [&](llvm::Instruction *inst) {
    if (recordedDerived.insert(inst).second) {
      derivedAddressInsts.push_back(inst);
    }
  };
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    if (!visited.insert(value).second) {
      continue;
    }
    for (llvm::User *user : value->users()) {
      auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
      if (instruction == nullptr) {
        return false;
      }
      if (llvm::isa<llvm::AddrSpaceCastInst>(instruction)) {
        // 跨地址空间派生一律拒绝：不允许 AS1 等别名进入拆分候选。
        return false;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
        if (load->getPointerOperand() != value || load->isVolatile() ||
            load->isAtomic() ||
            load->getPointerAddressSpace() != alloca.getAddressSpace()) {
          return false;
        }
        auto resolved = resolveNativeFrameConstantOffset(
            load->getPointerOperand(), layout, /*includeAligned=*/true,
            /*includeShadow=*/false);
        if (!resolved || resolved->first != &alloca ||
            !recordNativeSlotAccess(load, load->getType(), resolved->second,
                                    frameBytes, layout, accesses)) {
          return false;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(instruction)) {
        if (store->getPointerOperand() != value ||
            store->getValueOperand() == value || store->isVolatile() ||
            store->isAtomic() ||
            store->getPointerAddressSpace() != alloca.getAddressSpace()) {
          return false;
        }
        auto resolved = resolveNativeFrameConstantOffset(
            store->getPointerOperand(), layout, /*includeAligned=*/true,
            /*includeShadow=*/false);
        if (!resolved || resolved->first != &alloca) {
          return false;
        }
        if (!recordNativeSlotAccess(store,
                                    store->getValueOperand()->getType(),
                                    resolved->second, frameBytes, layout,
                                    accesses)) {
          return false;
        }
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(instruction)) {
        if (!value->getType()->isPointerTy() ||
            gep->getPointerOperand() != value ||
            !gep->getType()->isPointerTy() ||
            gep->getType()->getPointerAddressSpace() !=
                value->getType()->getPointerAddressSpace()) {
          return false;
        }
        recordDerived(gep);
        worklist.push_back(gep);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(instruction)) {
        if (!value->getType()->isPointerTy() ||
            cast->getOperand(0) != value ||
            !cast->getType()->isPointerTy() ||
            cast->getType()->getPointerAddressSpace() !=
                value->getType()->getPointerAddressSpace()) {
          return false;
        }
        recordDerived(cast);
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(instruction)) {
        if (cast->getOperand(0) != value ||
            !value->getType()->isPointerTy() ||
            value->getType()->getPointerAddressSpace() !=
                alloca.getAddressSpace()) {
          return false;
        }
        recordDerived(cast);
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(instruction)) {
        if (cast->getOperand(0) != value ||
            !cast->getType()->isPointerTy() ||
            cast->getType()->getPointerAddressSpace() !=
                alloca.getAddressSpace()) {
          return false;
        }
        recordDerived(cast);
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(instruction)) {
        if (cast->getOperand(0) != value) {
          return false;
        }
        recordDerived(cast);
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(instruction)) {
        if (cast->getOperand(0) != value) {
          return false;
        }
        recordDerived(cast);
        worklist.push_back(cast);
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(instruction)) {
        const unsigned opcode = binary->getOpcode();
        const bool allowedOpcode =
            opcode == llvm::Instruction::Add ||
            opcode == llvm::Instruction::Sub ||
            opcode == llvm::Instruction::Or;
        bool constantOperand = false;
        if (binary->getOperand(0) == value &&
            binary->getOperand(1) != value) {
          constantOperand =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
        } else if (binary->getOperand(1) == value &&
                   binary->getOperand(0) != value) {
          constantOperand =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(0));
        }
        if (!allowedOpcode || !constantOperand) {
          return false;
        }
        recordDerived(binary);
        worklist.push_back(binary);
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(instruction)) {
        if (isNativeFrameKeepCall(*call) &&
            call->getCalledOperand() != value &&
            llvm::is_contained(call->args(), value)) {
          continue;
        }
        return false;
      }
      return false;
    }
  }
  return true;
}

// PromoteSlots=false 仅供单测在提升前检查拆出 alloca 的对齐；生产路径恒为 true。
void splitNonEscapingNativeStackSlots(llvm::Function &function,
                                      NativeStackFrameCleanupSummary &summary,
                                      bool PromoteSlots = true) {
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return;
  }
  const llvm::DataLayout &layout = module->getDataLayout();
  llvm::BasicBlock &entry = function.getEntryBlock();

  struct CandidateFrame {
    llvm::AllocaInst *Alloca = nullptr;
    uint64_t FrameBytes = 0;
  };
  std::vector<CandidateFrame> candidates;
  for (llvm::Instruction &instruction : entry) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca == nullptr || !alloca->isStaticAlloca() ||
        !isNativeStackAlloca(*alloca, /*includeAligned=*/true,
                             /*includeShadow=*/false)) {
      continue;
    }
    auto *arrayType =
        llvm::dyn_cast<llvm::ArrayType>(alloca->getAllocatedType());
    auto *count =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(alloca->getArraySize());
    if (arrayType == nullptr || count == nullptr ||
        !arrayType->getElementType()->isIntegerTy(8)) {
      continue;
    }
    const llvm::APInt &countValue = count->getValue();
    if (countValue.getActiveBits() > 64) {
      continue;
    }
    uint64_t elementCount = arrayType->getNumElements();
    uint64_t allocaCount = countValue.getZExtValue();
    if (elementCount == 0 || allocaCount == 0 ||
        elementCount >
            std::numeric_limits<uint64_t>::max() / allocaCount) {
      continue;
    }
    uint64_t frameBytes = elementCount * allocaCount;
    if (frameBytes >
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      continue;
    }
    // 逃逸帧一律不拆：避免 SafeLowBound 盲拆与负偏移/container_of 别名破坏。
    if (nativeFrameEscapes(*alloca, {/*AllowICmp=*/false,
                                     /*AllowCallsiteSpHelper=*/false})) {
      continue;
    }
    candidates.push_back({alloca, frameBytes});
  }
  if (candidates.empty()) {
    return;
  }

  std::vector<llvm::AllocaInst *> newSlots;
  for (const CandidateFrame &candidate : candidates) {
    std::vector<NativeSlotAccess> accesses;
    std::vector<llvm::Instruction *> derivedAddressInsts;
    if (!collectNonEscapingFrameSlotAccesses(*candidate.Alloca,
                                             candidate.FrameBytes, layout,
                                             accesses, derivedAddressInsts)) {
      continue;
    }
    if (accesses.empty()) {
      continue;
    }

    struct AccessGroup {
      int64_t Offset = 0;
      uint64_t Size = 0;
      bool HasLoad = false;
      std::vector<NativeSlotAccess> Accesses;
    };
    std::map<std::pair<int64_t, uint64_t>, AccessGroup> groups;
    for (const NativeSlotAccess &access : accesses) {
      AccessGroup &group = groups[{access.Offset, access.Size}];
      group.Offset = access.Offset;
      group.Size = access.Size;
      group.HasLoad |= llvm::isa<llvm::LoadInst>(access.Access);
      group.Accesses.push_back(access);
    }
    for (const auto &groupEntry : groups) {
      const AccessGroup &group = groupEntry.second;
      bool overlapsAnyOther = false;
      for (const auto &otherEntry : groups) {
        if (&otherEntry.second == &group) {
          continue;
        }
        if (nativeByteRangesOverlap(group.Offset, group.Size,
                                    otherEntry.second.Offset,
                                    otherEntry.second.Size)) {
          overlapsAnyOther = true;
          break;
        }
      }
      if (overlapsAnyOther) {
        continue;
      }
      // 只写不读的槽可能仍承载后置 keep/外部观察所需的帧内容；拆分后
      // PromoteMemToReg 会直接删掉无读者的 store，因此保守保留在原帧中。
      if (!group.HasLoad) {
        continue;
      }
      llvm::Type *slotType = group.Accesses.front().Type;
      bool typeConsistent = true;
      for (const NativeSlotAccess &access : group.Accesses) {
        if (access.Type != slotType) {
          typeConsistent = false;
          break;
        }
      }
      if (!typeConsistent ||
          !(slotType->isIntegerTy() || slotType->isFloatingPointTy() ||
            slotType->isPointerTy())) {
        continue;
      }
      llvm::Align slotAlign = candidate.Alloca->getAlign();
      for (const NativeSlotAccess &access : group.Accesses) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(access.Access)) {
          slotAlign = std::max(slotAlign, load->getAlign());
        } else if (auto *store =
                       llvm::dyn_cast<llvm::StoreInst>(access.Access)) {
          slotAlign = std::max(slotAlign, store->getAlign());
        }
      }
      llvm::IRBuilder<> entryBuilder(&entry, entry.begin());
      llvm::AllocaInst *slot = entryBuilder.CreateAlloca(
          slotType, candidate.Alloca->getAddressSpace(), nullptr,
          "stack_slot_" + std::to_string(group.Offset));
      slot->setAlignment(slotAlign);
      for (const NativeSlotAccess &access : group.Accesses) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(access.Access)) {
          load->setOperand(llvm::LoadInst::getPointerOperandIndex(), slot);
        } else if (auto *store =
                       llvm::dyn_cast<llvm::StoreInst>(access.Access)) {
          store->setOperand(llvm::StoreInst::getPointerOperandIndex(), slot);
        }
      }
      ++summary.SplitNonEscapingSlots;
      newSlots.push_back(slot);
    }
    // 派生地址指令可能因多层 ptrtoint -> add -> inttoptr 而形成链式依赖；
    // 反复清理到不动点，确保所有失活的纯地址计算指令都被删除。
    bool erasedDerived = true;
    while (erasedDerived) {
      erasedDerived = false;
      for (llvm::Instruction *&instruction : derivedAddressInsts) {
        if (instruction == nullptr || instruction->getParent() == nullptr ||
            !instruction->use_empty()) {
          continue;
        }
        instruction->eraseFromParent();
        instruction = nullptr;
        erasedDerived = true;
      }
    }
  }

  if (PromoteSlots && !newSlots.empty()) {
    std::vector<llvm::AllocaInst *> promotable;
    for (llvm::AllocaInst *slot : newSlots) {
      if (llvm::isAllocaPromotable(slot)) {
        promotable.push_back(slot);
      }
    }
    if (!promotable.empty()) {
      llvm::DominatorTree dominatorTree(function);
      llvm::PromoteMemToReg(promotable, dominatorTree);
      summary.PromotedSplitSlots += promotable.size();
    }
  }
}

void cleanupRegisterBookkeeping(llvm::Function &function,
                                const std::set<std::string> &registers,
                                NativeStackFrameCleanupSummary &summary) {
  std::map<llvm::BasicBlock *, std::set<std::string>> liveIn;
  std::map<llvm::BasicBlock *, std::set<std::string>> liveOut;
  std::vector<llvm::BasicBlock *> blocks;
  for (llvm::BasicBlock &block : function) {
    blocks.push_back(&block);
  }

  auto transferBlock = [&](llvm::BasicBlock &block,
                           std::set<std::string> live) {
    for (auto instIt = block.rbegin(); instIt != block.rend(); ++instIt) {
      llvm::Instruction &inst = *instIt;
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (!load->use_empty()) {
          for (const std::string &name : registers) {
            if (loadReadsRegister(*load, name)) {
              live.insert(name);
              break;
            }
          }
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        for (const std::string &name : registers) {
          if (isRegisterAccess(*store, name)) {
            live.erase(name);
            break;
          }
        }
      }
    }
    return live;
  };

  bool changed = true;
  while (changed) {
    changed = false;
    for (auto blockIt = blocks.rbegin(); blockIt != blocks.rend(); ++blockIt) {
      llvm::BasicBlock &block = **blockIt;
      std::set<std::string> out;
      for (llvm::BasicBlock *succ : llvm::successors(&block)) {
        auto found = liveIn.find(succ);
        if (found != liveIn.end()) {
          out.insert(found->second.begin(), found->second.end());
        }
      }
      std::set<std::string> in = transferBlock(block, out);
      changed |= liveOut[&block] != out || liveIn[&block] != in;
      liveOut[&block] = std::move(out);
      liveIn[&block] = std::move(in);
    }
  }

  std::vector<llvm::Instruction *> dead;
  for (llvm::BasicBlock &block : function) {
    std::set<std::string> live = liveOut[&block];
    for (auto instIt = block.rbegin(); instIt != block.rend(); ++instIt) {
      llvm::Instruction &inst = *instIt;
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        for (const std::string &name : registers) {
          if (loadReadsRegister(*load, name)) {
            if (load->use_empty()) {
              dead.push_back(load);
            } else {
              live.insert(name);
            }
            break;
          }
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        for (const std::string &name : registers) {
          if (isRegisterAccess(*store, name)) {
            if (live.count(name) == 0) {
              dead.push_back(store);
            } else {
              live.erase(name);
            }
            break;
          }
        }
      }
    }
  }

  for (llvm::Instruction *inst : dead) {
    if (inst->getParent() == nullptr) {
      continue;
    }
    if (llvm::isa<llvm::LoadInst>(inst)) {
      ++summary.RegisterLoadsRemoved;
    } else if (llvm::isa<llvm::StoreInst>(inst)) {
      ++summary.RegisterStoresRemoved;
    }
    eraseInstructionOnly(*inst);
  }
}

// ===== Win64 MSVC __chkstk 栈探测识别与折叠 =====
//
// MSVC amd64/chkstk.asm 在栈帧大于 4KB 时由序言调用：调用前把帧大小放进
// RAX，helper 以 4KB 步长循环探测栈页，内部只写 RSP/R10/R11/flags，返回后
// RAX 与 RSP 保持调用前状态。这里先做模块级 helper 识别和调用点折叠，把
// `sub rsp, C` 变成常量 `add rsp, -C`，后续栈帧重写才能把大栈帧访问收进
// notdec_stack.native。识别不到或护栏不满足时保守跳过。

bool isWin64ChkstkRegisterGlobal(const llvm::GlobalVariable *global) {
  return global != nullptr && global->hasMetadata("notdec.register");
}

bool isAllowedWin64ChkstkRegisterWrite(const llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return false;
  }
  std::string name = registerName(*global);
  return name == "RSP" || name == "R10" || name == "R11" ||
         name == "CF" || name == "OF" || name == "SF" ||
         name == "ZF" || name == "PF" || name == "AF";
}

bool isWin64ChkstkAllowedFlagRegister(const llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return false;
  }
  std::string name = registerName(*global);
  return name == "CF" || name == "OF" || name == "SF" ||
         name == "ZF" || name == "PF" || name == "AF";
}

const llvm::GlobalVariable *
findModuleRegisterGlobal(const llvm::Module &module, llvm::StringRef name) {
  const llvm::GlobalVariable *result = nullptr;
  for (const llvm::GlobalVariable &global : module.globals()) {
    if (registerName(global) != name) {
      continue;
    }
    if (result != nullptr) {
      return nullptr;
    }
    result = &global;
  }
  return result;
}

bool basicBlockIsInCycle(const llvm::BasicBlock &block) {
  const llvm::Instruction *term = block.getTerminator();
  if (term == nullptr) {
    return false;
  }
  llvm::SmallVector<const llvm::BasicBlock *, 16> worklist;
  llvm::SmallPtrSet<const llvm::BasicBlock *, 16> visited;
  auto pushSuccessor = [&](const llvm::BasicBlock *succ) -> bool {
    if (succ == &block) {
      return true;
    }
    if (visited.insert(succ).second) {
      worklist.push_back(succ);
    }
    return false;
  };
  for (unsigned index = 0; index < term->getNumSuccessors(); ++index) {
    if (pushSuccessor(term->getSuccessor(index))) {
      return true;
    }
  }
  while (!worklist.empty()) {
    const llvm::Instruction *curTerm = worklist.pop_back_val()->getTerminator();
    if (curTerm == nullptr) {
      continue;
    }
    for (unsigned index = 0; index < curTerm->getNumSuccessors(); ++index) {
      if (pushSuccessor(curTerm->getSuccessor(index))) {
        return true;
      }
    }
  }
  return false;
}

bool isWin64ChkstkAllowedCall(const llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  llvm::StringRef name = callee->getName();
  return name.starts_with("llvm.") || name.starts_with("notdec.partial_");
}

bool hasWin64ChkstkStackLimitRead(const llvm::Function &function) {
  for (const llvm::BasicBlock &block : function) {
    for (const llvm::Instruction &instruction : block) {
      const auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
      if (load == nullptr || !loadReadsRegister(*load, "GS_OFFSET")) {
        continue;
      }
      for (const llvm::User *user : load->users()) {
        const auto *add = llvm::dyn_cast<llvm::BinaryOperator>(user);
        if (add == nullptr || add->getOpcode() != llvm::Instruction::Add ||
            !add->getType()->isIntegerTy(64)) {
          continue;
        }
        bool addsSixteen = false;
        for (int index = 0; index < 2; ++index) {
          if (add->getOperand(index) != load) {
            continue;
          }
          const auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(add->getOperand(1 - index));
          addsSixteen = constant != nullptr &&
                        constant->getBitWidth() <= 64 &&
                        constant->getSExtValue() == 16;
        }
        if (!addsSixteen) {
          continue;
        }
        for (const llvm::User *addUser : add->users()) {
          const auto *pointer = llvm::dyn_cast<llvm::IntToPtrInst>(addUser);
          if (pointer == nullptr) {
            continue;
          }
          for (const llvm::User *pointerUser : pointer->users()) {
            if (llvm::isa<llvm::LoadInst>(pointerUser)) {
              return true;
            }
          }
        }
      }
    }
  }
  return false;
}

bool win64ChkstkReadsRax(const llvm::Function &function,
                         const llvm::GlobalVariable *rax) {
  for (const llvm::BasicBlock &block : function) {
    for (const llvm::Instruction &instruction : block) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        if (load->getPointerOperand()->stripPointerCasts() == rax ||
            loadReadsRegister(*load, "RAX")) {
          return true;
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr || call->arg_size() == 0) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr ||
          !callee->getName().starts_with("notdec.partial_read")) {
        continue;
      }
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          call->getArgOperand(0)->stripPointerCasts());
      if (global != nullptr && registerName(*global) == "RAX") {
        return true;
      }
    }
  }
  return false;
}

bool isWin64ChkstkProbeInstruction(const llvm::Instruction &instruction) {
  auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&instruction);
  if (binary == nullptr || !binary->getType()->isIntegerTy(64)) {
    return false;
  }
  if (binary->getOpcode() == llvm::Instruction::Add) {
    for (int index = 0; index < 2; ++index) {
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(index));
      if (constant != nullptr && constant->getBitWidth() <= 64 &&
          constant->getSExtValue() == -4096) {
        return true;
      }
    }
    return false;
  }
  if (binary->getOpcode() == llvm::Instruction::Sub) {
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
    return constant != nullptr && constant->getBitWidth() <= 64 &&
           constant->getSExtValue() == 4096;
  }
  return false;
}

bool win64ChkstkWritesOnlyAllowedRegisters(const llvm::Function &function) {
  for (const llvm::BasicBlock &block : function) {
    for (const llvm::Instruction &instruction : block) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            store->getPointerOperand()->stripPointerCasts());
        if (!isWin64ChkstkRegisterGlobal(global)) {
          continue;
        }
        if (!isAllowedWin64ChkstkRegisterWrite(global)) {
          return false;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call)) {
          if (isWin64ChkstkRegisterGlobal(partial->Global) &&
              !isAllowedWin64ChkstkRegisterWrite(partial->Global)) {
            return false;
          }
        }
      }
    }
  }
  return true;
}

bool parseWin64ChkstkRspAdjust(const llvm::StoreInst &store,
                               const llvm::GlobalVariable *rsp,
                               int64_t &delta) {
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      store.getPointerOperand()->stripPointerCasts());
  if (global == nullptr || global != rsp) {
    return false;
  }
  auto *binary =
      llvm::dyn_cast<llvm::BinaryOperator>(store.getValueOperand());
  if (binary == nullptr || !binary->getType()->isIntegerTy(64)) {
    return false;
  }
  if (binary->getOpcode() == llvm::Instruction::Add) {
    for (int index = 0; index < 2; ++index) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(binary->getOperand(index));
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1 - index));
      if (load == nullptr || constant == nullptr ||
          constant->getBitWidth() > 64) {
        continue;
      }
      auto *loadGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
          load->getPointerOperand()->stripPointerCasts());
      if (loadGlobal != rsp) {
        continue;
      }
      delta = constant->getSExtValue();
      return true;
    }
    return false;
  }
  if (binary->getOpcode() == llvm::Instruction::Sub) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(binary->getOperand(0));
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
    if (load == nullptr || constant == nullptr ||
        constant->getBitWidth() > 64) {
      return false;
    }
    auto *loadGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    if (loadGlobal != rsp) {
      return false;
    }
    int64_t value = constant->getSExtValue();
    if (value == std::numeric_limits<int64_t>::min()) {
      return false;
    }
    delta = -value;
    return true;
  }
  return false;
}

bool isWin64ChkstkHelper(const llvm::Function &function) {
  if (function.isDeclaration() || !function.arg_empty() ||
      !function.getReturnType()->isVoidTy()) {
    return false;
  }
  const llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return false;
  }
  const llvm::GlobalVariable *rsp =
      findModuleRegisterGlobal(*module, "RSP");
  const llvm::GlobalVariable *rax =
      findModuleRegisterGlobal(*module, "RAX");
  if (rsp == nullptr || rax == nullptr) {
    return false;
  }

  // 1) 除 llvm.* / notdec.partial_* 外无任何调用。
  for (const llvm::BasicBlock &block : function) {
    for (const llvm::Instruction &instruction : block) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        if (!isWin64ChkstkAllowedCall(*call)) {
          return false;
        }
      }
    }
  }
  // 2) 读取 GS_OFFSET + 16 (TEB.StackLimit)。
  if (!hasWin64ChkstkStackLimitRead(function)) {
    return false;
  }
  // 3) 读取 RAX。
  if (!win64ChkstkReadsRax(function, rax)) {
    return false;
  }
  // 4) 循环块内存在 4KB 步长探测。
  bool hasProbeLoop = false;
  for (const llvm::BasicBlock &block : function) {
    if (!basicBlockIsInCycle(block)) {
      continue;
    }
    for (const llvm::Instruction &instruction : block) {
      if (isWin64ChkstkProbeInstruction(instruction)) {
        hasProbeLoop = true;
        break;
      }
    }
    if (hasProbeLoop) {
      break;
    }
  }
  if (!hasProbeLoop) {
    return false;
  }
  // 5) 写寄存器全局仅限 {RSP, R10, R11, flags}。
  if (!win64ChkstkWritesOnlyAllowedRegisters(function)) {
    return false;
  }
  // 6) 入口 RSP - 16，返回前 RSP + 16。
  bool entryAllocates = false;
  const llvm::BasicBlock &entry = function.getEntryBlock();
  for (const llvm::Instruction &instruction : entry) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    int64_t delta = 0;
    if (store != nullptr && parseWin64ChkstkRspAdjust(*store, rsp, delta) &&
        delta == -16) {
      entryAllocates = true;
      break;
    }
  }
  if (!entryAllocates) {
    return false;
  }
  bool returnRestores = false;
  for (const llvm::BasicBlock &block : function) {
    bool sawReturn = false;
    for (const llvm::Instruction &instruction : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      int64_t delta = 0;
      if (store != nullptr && parseWin64ChkstkRspAdjust(*store, rsp, delta) &&
          delta == 16) {
        sawReturn = true;
      } else if (sawReturn && llvm::isa<llvm::ReturnInst>(instruction)) {
        returnRestores = true;
        break;
      }
    }
    if (returnRestores) {
      break;
    }
  }
  return returnRestores;
}

bool isWin64ChkstkRaxWrite(const llvm::Instruction &instruction,
                           const llvm::GlobalVariable *rax) {
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
    return rax != nullptr &&
           store->getPointerOperand()->stripPointerCasts() == rax;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    if (std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call)) {
      return rax != nullptr && partial->Global == rax;
    }
  }
  return false;
}

std::optional<uint64_t> findWin64ChkstkRaxConstantBefore(
    const llvm::CallInst &call, const llvm::GlobalVariable *rax,
    const llvm::GlobalVariable *rsp) {
  uint64_t knownMask = 0;
  uint64_t knownValue = 0;
  auto recordBits = [&](uint64_t offset, uint32_t width, bool isConstant,
                        uint64_t constantValue) -> bool {
    if (offset >= 64 || width == 0 || width > 64 || offset + width > 64) {
      return false;
    }
    uint64_t widthMask =
        width == 64 ? ~uint64_t(0) : ((uint64_t(1) << width) - 1);
    uint64_t rangeMask = widthMask << offset;
    uint64_t newBits = rangeMask & ~knownMask;
    if (newBits == 0) {
      return true;
    }
    if (!isConstant) {
      return false;
    }
    uint64_t bits = width == 64
                        ? constantValue
                        : ((constantValue & widthMask) << offset);
    knownValue = (knownValue & ~newBits) | (bits & newBits);
    knownMask |= rangeMask;
    return true;
  };

  for (const llvm::Instruction *cursor = call.getPrevNode();
       cursor != nullptr; cursor = cursor->getPrevNode()) {
    if (isWin64ChkstkRaxWrite(*cursor, rax)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(cursor)) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
        bool constantOk =
            constant != nullptr && constant->getBitWidth() == 64;
        if (!recordBits(0, 64, constantOk,
                        constantOk ? constant->getZExtValue() : 0)) {
          return std::nullopt;
        }
      } else if (auto *raxCall = llvm::dyn_cast<llvm::CallBase>(cursor)) {
        std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*raxCall);
        if (!partial || partial->FullWidth != 64 ||
            partial->WriteWidth == 0 || partial->WriteWidth > 64) {
          return std::nullopt;
        }
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(partial->Value);
        bool constantOk =
            constant != nullptr &&
            constant->getBitWidth() == partial->WriteWidth;
        if (!recordBits(partial->BitOffset, partial->WriteWidth, constantOk,
                        constantOk ? constant->getZExtValue() : 0)) {
          return std::nullopt;
        }
      }
      if (knownMask == ~uint64_t(0)) {
        return knownValue;
      }
      continue;
    }

    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(cursor)) {
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          store->getPointerOperand()->stripPointerCasts());
      if (global != nullptr && global == rsp) {
        continue;
      }
      if (isWin64ChkstkRegisterGlobal(global) &&
          isWin64ChkstkAllowedFlagRegister(global)) {
        continue;
      }
      return std::nullopt;
    }
    if (llvm::isa<llvm::CallBase>(cursor)) {
      return std::nullopt;
    }
    if (llvm::isa<llvm::LoadInst>(cursor) ||
        llvm::isa<llvm::BinaryOperator>(cursor) ||
        llvm::isa<llvm::ICmpInst>(cursor) ||
        llvm::isa<llvm::CastInst>(cursor) ||
        llvm::isa<llvm::SelectInst>(cursor) ||
        llvm::isa<llvm::ExtractValueInst>(cursor) ||
        llvm::isa<llvm::GetElementPtrInst>(cursor) ||
        llvm::isa<llvm::PHINode>(cursor) ||
        llvm::isa<llvm::FreezeInst>(cursor)) {
      continue;
    }
    return std::nullopt;
  }
  return std::nullopt;
}

bool isWin64ChkstkSingleCallThunk(
    const llvm::Function &function,
    const llvm::SmallPtrSetImpl<llvm::Function *> &helpers) {
  if (function.isDeclaration() || !function.hasInternalLinkage() ||
      !function.arg_empty() || !function.getReturnType()->isVoidTy()) {
    return false;
  }
  if (function.size() != 1) {
    return false;
  }
  const llvm::BasicBlock &entry = function.getEntryBlock();
  if (entry.size() != 2) {
    return false;
  }
  const llvm::Instruction *first = &entry.front();
  const auto *call = llvm::dyn_cast<llvm::CallInst>(first);
  if (call == nullptr || !call->arg_empty() ||
      !call->getType()->isVoidTy()) {
    return false;
  }
  llvm::Function *callee = call->getCalledFunction();
  if (callee == nullptr || helpers.count(callee) == 0) {
    return false;
  }
  const auto *ret =
      llvm::dyn_cast<llvm::ReturnInst>(first->getNextNode());
  return ret != nullptr && ret->getNumOperands() == 0 &&
         ret->getNextNode() == nullptr;
}

void foldWin64ChkstkCalls(llvm::Module &module) {
  llvm::SmallVector<llvm::Function *, 8> helpers;
  llvm::SmallPtrSet<llvm::Function *, 8> helperSet;
  for (llvm::Function &function : module) {
    if (!isWin64ChkstkHelper(function)) {
      continue;
    }
    helpers.push_back(&function);
    helperSet.insert(&function);
  }
  if (helpers.empty()) {
    return;
  }

  llvm::GlobalVariable *rax = findFramePointerGlobal(module, "RAX");
  llvm::GlobalVariable *rsp = findFramePointerGlobal(module, "RSP");
  if (rax == nullptr || rsp == nullptr) {
    return;
  }

  llvm::SmallVector<llvm::Function *, 8> thunks;
  llvm::SmallPtrSet<llvm::Function *, 8> thunkSet;
  for (llvm::Function &function : module) {
    if (!isWin64ChkstkSingleCallThunk(function, helperSet)) {
      continue;
    }
    thunks.push_back(&function);
    thunkSet.insert(&function);
  }

  llvm::SmallVector<llvm::CallInst *, 16> callsites;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            (helperSet.count(callee) != 0 || thunkSet.count(callee) != 0)) {
          callsites.push_back(call);
        }
      }
    }
  }

  llvm::Type *i64 = llvm::Type::getInt64Ty(module.getContext());
  for (llvm::CallInst *call : callsites) {
    if (call->getParent() == nullptr || !call->arg_empty() ||
        !call->getType()->isVoidTy()) {
      continue;
    }
    std::optional<uint64_t> constant =
        findWin64ChkstkRaxConstantBefore(*call, rax, rsp);
    if (!constant) {
      continue;
    }
    uint64_t frameSize = *constant;
    llvm::Constant *frameConstant =
        llvm::ConstantInt::get(i64, frameSize);

    llvm::SmallVector<llvm::LoadInst *, 4> loads;
    for (llvm::Instruction *cursor = call->getNextNode(); cursor != nullptr;
         cursor = cursor->getNextNode()) {
      if (isWin64ChkstkRaxWrite(*cursor, rax)) {
        break;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(cursor)) {
        if (load->getType()->isIntegerTy(64) &&
            load->getPointerOperand()->stripPointerCasts() == rax) {
          loads.push_back(load);
        }
        continue;
      }
      if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(cursor)) {
        llvm::Function *callee = otherCall->getCalledFunction();
        if (callee == nullptr) {
          break;
        }
        llvm::StringRef name = callee->getName();
        if (!name.starts_with("llvm.") &&
            !name.starts_with("notdec.partial_")) {
          break;
        }
      }
    }

    for (llvm::LoadInst *load : loads) {
      if (load->getParent() == nullptr) {
        continue;
      }
      llvm::SmallVector<llvm::BinaryOperator *, 4> frameSubs;
      for (llvm::User *user : load->users()) {
        auto *sub = llvm::dyn_cast<llvm::BinaryOperator>(user);
        if (sub != nullptr && sub->getOpcode() == llvm::Instruction::Sub &&
            sub->getType()->isIntegerTy(64) && sub->getOperand(1) == load) {
          frameSubs.push_back(sub);
        }
      }
      for (llvm::BinaryOperator *sub : frameSubs) {
        if (sub->getParent() == nullptr) {
          continue;
        }
        llvm::Constant *negFrameSize =
            llvm::ConstantInt::get(i64, static_cast<uint64_t>(0) - frameSize);
        llvm::IRBuilder<> addBuilder(sub);
        llvm::Value *add = addBuilder.CreateAdd(
            sub->getOperand(0), negFrameSize, "");
        if (auto *addInst = llvm::dyn_cast<llvm::Instruction>(add)) {
          addInst->takeName(sub);
          addInst->setDebugLoc(sub->getDebugLoc());
        }
        sub->replaceAllUsesWith(add);
        sub->eraseFromParent();
      }
      load->replaceAllUsesWith(frameConstant);
      if (load->use_empty()) {
        load->eraseFromParent();
      }
    }
    call->eraseFromParent();
  }

  for (llvm::Function *thunk : thunks) {
    if (thunk->getParent() == nullptr) {
      continue;
    }
    if (thunk->hasInternalLinkage() && thunk->use_empty()) {
      thunk->eraseFromParent();
    }
  }
  for (llvm::Function *helper : helpers) {
    if (helper->getParent() == nullptr) {
      continue;
    }
    if (helper->hasInternalLinkage() && helper->use_empty()) {
      helper->eraseFromParent();
    }
  }
}

} // namespace

// Test-accessible split entry point. PromoteSlots=false keeps the split
// stack_slot_* allocas alive so unit tests can inspect their alignment before
// PromoteMemToReg removes them.
void splitNonEscapingNativeStackSlotsForTest(
    llvm::Function &function, NativeStackFrameCleanupSummary &summary,
    bool PromoteSlots) {
  splitNonEscapingNativeStackSlots(function, summary, PromoteSlots);
}

NativeFramePointerFoldSummary
runNativeFramePointerFold(llvm::Module &module) {
  NativeFramePointerFoldSummary summary;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi || abi->StackPointerRegister.empty()) {
    return summary;
  }
  std::vector<std::string> framePointers = framePointerRegisterNames(*abi);
  if (framePointers.empty()) {
    return summary;
  }
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    bool folded = false;
    for (const std::string &framePointer : framePointers) {
      uint64_t replaced = replaceFramePointerLoads(
          function, framePointer, abi->StackPointerRegister);
      summary.LoadsFolded += replaced;
      if (replaced != 0) {
        folded = true;
      }
    }
    if (folded) {
      ++summary.FunctionsFolded;
    }
  }
  return summary;
}

NativeStackFrameRewriteSummary
runNativeStackFrameRewrite(llvm::Module &module,
                           const NativeStackFrameRewriteOptions &options) {
  NativeStackFrameRewriteSummary summary;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi || abi->StackPointerRegister.empty()) {
    return summary;
  }

  summary.StackPointerRegister = abi->StackPointerRegister;
  summary.IgnoredRegisters.insert(abi->StackPointerRegister);

  if (isX86_64Win64Abi(*abi)) {
    foldWin64ChkstkCalls(module);
  }

  // phase 0：帧指针 load 折叠（总是执行）。做完之后 callee 的 RBP+16
  // 栈参数读对 NativeStackAddressAnalysis 来说就是 RSP+16。
  NativeFramePointerFoldSummary fold = runNativeFramePointerFold(module);
  summary.FramePointerLoadsReplaced = fold.LoadsFolded;

  // phase 1：pad slot 识别/改写（附属功能）。必须在 native frame 改写之前，
  // 因为 `sp_call + D` 的位置关系只在 pre-frame 形式上存在。
  NativeStackPadSlotOptions padOptions;
  padOptions.Rewrite = options.RewritePadSlots;
  padOptions.UnknownExternalCallee = options.UnknownExternalCallee;
  padOptions.PrintExamples = options.PrintPadExamples;
  padOptions.MaxExamples = options.MaxPadExamples;
  padOptions.CallsiteHints = options.CallsiteHints;
  padOptions.ExternalPrototypes = options.ExternalPrototypes;
  summary.PadSlots = runNativeStackPadSlotPhase(module, padOptions);

  // phase 2：把 SP 访存改写成 native frame。
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    if (rewriteFunctionStackAccesses(function, abi->StackPointerRegister,
                                     summary)) {
      ++summary.FunctionsRewritten;
    }
  }

  // register-elimination 用这个标记判断 frame rewrite 是否已经作为 stage
  // 跑过；没有就跑 fallback，避免自定义 pipeline 缺 stage 时静默出错。
  module.getOrInsertNamedMetadata("notdec.stack_frame.rewritten");

  if (options.PrintSummary) {
    printNativeStackFrameRewriteSummary(summary, llvm::errs());
  }
  return summary;
}

NativeStackFrameCleanupSummary
runNativeStackFrameCleanup(llvm::Module &module,
                           const NativeStackFrameCleanupOptions &options) {
  NativeStackFrameCleanupSummary summary;
  if (options.Registers.empty()) {
    return summary;
  }
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    NativeStackFrameRewriteSummary rewriteSummary;
    for (const std::string &name : options.Registers) {
      if (isFramePointerRegisterName(name) &&
          !options.StackPointerRegister.empty()) {
        rewriteSummary.FramePointerLoadsReplaced += replaceFramePointerLoads(
            function, name, options.StackPointerRegister);
      }
    }
    if (!options.StackPointerRegister.empty() &&
        rewriteFunctionStackAccesses(function, options.StackPointerRegister,
                                     rewriteSummary)) {
      summary.AccessesRewritten += rewriteSummary.AccessesRewritten;
    }
    summary.FramePointerLoadsReplaced +=
        rewriteSummary.FramePointerLoadsReplaced;
    cleanupRegisterBookkeeping(function, options.Registers, summary);
    cleanupStackAllocaAccesses(function, options.StackPointerRegister,
                               summary);
    cleanupRegisterBookkeeping(function, options.Registers, summary);
    splitNonEscapingNativeStackSlots(function, summary);
  }
  if (options.PrintSummary) {
    printNativeStackFrameCleanupSummary(summary, llvm::errs());
  }
  return summary;
}

void printNativeStackFrameRewriteSummary(
    const NativeStackFrameRewriteSummary &summary, llvm::raw_ostream &os) {
  os << "Native stack frame rewrite: functions=" << summary.FunctionsSeen
     << " rewritten=" << summary.FunctionsRewritten
     << " accesses=" << summary.AccessesRewritten
     << " frame_pointer_loads=" << summary.FramePointerLoadsReplaced
     << " ignored_registers=";
  for (const std::string &name : summary.IgnoredRegisters) {
    os << name << ' ';
  }
  os << '\n';
}

void printNativeStackFrameCleanupSummary(
    const NativeStackFrameCleanupSummary &summary, llvm::raw_ostream &os) {
  os << "Native stack frame cleanup: functions=" << summary.FunctionsSeen
     << " accesses=" << summary.AccessesRewritten
     << " frame_pointer_loads=" << summary.FramePointerLoadsReplaced
     << " register_loads=" << summary.RegisterLoadsRemoved
     << " register_stores=" << summary.RegisterStoresRemoved
     << " alloca_loads=" << summary.StackAllocaLoadsRemoved
     << " alloca_stores=" << summary.StackAllocaStoresRemoved
     << " allocas=" << summary.StackAllocasRemoved
     << " split_slots=" << summary.SplitNonEscapingSlots
     << " promoted_split_slots=" << summary.PromotedSplitSlots
     << " escaped_objects=" << summary.EscapedStackObjects
     << " escaped_stores_kept=" << summary.EscapedFrameStoresKept << '\n';
}

} // namespace notdec::bin2llvm
