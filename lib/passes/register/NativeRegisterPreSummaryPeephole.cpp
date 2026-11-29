#include "notdec-bin2llvm/passes/register/NativeRegisterPreSummaryPeephole.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterValueRange.h"

#include "PeepholeUtils.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <map>
#include <optional>
#include <tuple>

namespace notdec::bin2llvm {
namespace {

struct NarrowUse {
  llvm::Instruction *Root = nullptr;
  llvm::Instruction *Middle = nullptr;
  uint64_t BitOffset = 0;
};

llvm::GlobalVariable *fullRegisterLoadGlobal(llvm::LoadInst &load) {
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      load.getPointerOperand()->stripPointerCasts());
  if (global == nullptr || global->getMetadata("notdec.register") == nullptr ||
      load.getMetadata("notdec.register.access") == nullptr) {
    return nullptr;
  }
  auto *loadType = llvm::dyn_cast<llvm::IntegerType>(load.getType());
  auto *globalType = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
  if (loadType == nullptr || globalType == nullptr || loadType != globalType) {
    return nullptr;
  }
  return global;
}

std::optional<NarrowUse> narrowUseFromFullLoad(llvm::LoadInst &load,
                                               unsigned fullWidth) {
  if (!load.hasOneUse()) {
    return std::nullopt;
  }

  auto *user = llvm::dyn_cast<llvm::Instruction>(*load.user_begin());
  if (user == nullptr) {
    return std::nullopt;
  }

  if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(user)) {
    unsigned readWidth = trunc->getType()->getIntegerBitWidth();
    if (readWidth < fullWidth) {
      return NarrowUse{trunc, nullptr, 0};
    }
    return std::nullopt;
  }

  if (user->getOpcode() != llvm::Instruction::LShr || !user->hasOneUse()) {
    return std::nullopt;
  }
  std::optional<uint64_t> bitOffset = constantShiftAmount(user->getOperand(1));
  if (!bitOffset || *bitOffset >= fullWidth) {
    return std::nullopt;
  }
  auto *trunc = llvm::dyn_cast<llvm::TruncInst>(*user->user_begin());
  if (trunc == nullptr) {
    return std::nullopt;
  }
  unsigned readWidth = trunc->getType()->getIntegerBitWidth();
  if (readWidth == 0 || readWidth > fullWidth - *bitOffset) {
    return std::nullopt;
  }
  return NarrowUse{trunc, user, *bitOffset};
}

llvm::CallInst *createPartialRead(llvm::LoadInst &load,
                                  llvm::GlobalVariable &global,
                                  llvm::Instruction &insertBefore,
                                  uint64_t bitOffset) {
  auto *fullType = llvm::cast<llvm::IntegerType>(load.getType());
  auto *readType = llvm::cast<llvm::IntegerType>(insertBefore.getType());
  llvm::Module *module = load.getModule();
  llvm::IRBuilder<> builder(&insertBefore);
  llvm::Function *partialRead = getOrInsertNativeRegisterPartialRead(
      *module, global.getType(), readType, fullType->getBitWidth(),
      readType->getBitWidth());
  llvm::CallInst *call = builder.CreateCall(
      partialRead,
      {&global, llvm::ConstantInt::get(
                    llvm::Type::getInt64Ty(load.getContext()), bitOffset)},
      insertBefore.getName());
  if (llvm::MDNode *metadata = load.getMetadata("notdec.register.access")) {
    call->setMetadata("notdec.register.access", metadata);
  }
  return call;
}

bool rewriteLoad(llvm::LoadInst &load,
                 NativeRegisterPreSummaryPeepholeSummary &summary) {
  llvm::GlobalVariable *global = fullRegisterLoadGlobal(load);
  if (global == nullptr) {
    return false;
  }
  ++summary.FullRegisterLoadsSeen;
  unsigned fullWidth = load.getType()->getIntegerBitWidth();
  if (fullWidth > 64) {
    return false;
  }
  if (!load.hasOneUse()) {
    ++summary.MultiUseLoadsSkipped;
    return false;
  }

  std::optional<NarrowUse> use = narrowUseFromFullLoad(load, fullWidth);
  if (!use) {
    return false;
  }

  llvm::CallInst *partialRead =
      createPartialRead(load, *global, *use->Root, use->BitOffset);
  use->Root->replaceAllUsesWith(partialRead);
  use->Root->eraseFromParent();
  if (use->Middle != nullptr && use->Middle->use_empty()) {
    use->Middle->eraseFromParent();
  }
  if (load.use_empty()) {
    load.eraseFromParent();
  }

  ++summary.Rewrites;
  if (use->BitOffset == 0 && use->Middle == nullptr) {
    ++summary.DirectTruncRewrites;
  } else {
    ++summary.ShiftTruncRewrites;
  }
  return true;
}

// ===== 按"观察宽度"收窄寄存器读：GCC 常拿宽指令算窄值 =====
//
// GCC 对窄值（char、16 位值）经常用 32 位指令算、只观察低位，常见三种形态：
//   - switch 跳转表下标：`leal -lo(%rdx), %ecx; cmpb $range, %cl; movzbl %cl, %ecx`
//     （gcc/expr.cc 的 try_tablejump / do_tablejump；clang 不生成这个形状）；
//   - 字节自增自减：`movb X, %dl; ...; decl %edx; ...; movb %dl, Y`；
//   - 寄存器搬移：`movzbl X, %esi; ...; mov ebx, esi; ...; movb %bl, Y`。
// 共同点：写进寄存器的值最后只被低 K 位观察。提升后每次读都是 partial_read，
// 宽的那次"高位没有人看"，却会被记成入口依赖并沿调用图放大。
//
// 规则（要么整条链都成立、要么整体跳过）：
//   1. 锚点：一次寄存器写 partial_write.i{writeWidth}(@R2, %v, 0) + 写回读 / zext / 整存；
//   2. 观察宽度：从这个写走到 @R2 下一次写，收集每次读覆盖到的最高位，取最大值 K；
//      这段里出现比本次写更宽的观察、整寄存器 load、真实 call、ret 逃逸就跳过；
//   3. 反向 use-def：从 %v 出发，只走低位封闭的运算（加/减/乘/与/或/异或宽度不变，
//      常量左移减 c、常量右移加 c），遇到 partial_read.iW 且 K < W 就记成收窄目标；
//      load 结果、调用结果、参数、除法、比较、变量移位都是边界，不再往回走；
//   4. 使用者闭包：被改动过的值，使用者必须都还在这条链上（或就是那次写）。
// 只收窄读：运算和写都保持原类型——收窄写会让寄存器高位不再被覆盖，在按位 may
// 记账里反而制造更多入口读。
//
// 低位等价：加/减/乘/与/或/异或的结果低 K 位只取决于操作数的低 K 位（进位只往上走）；
// 左移 c 位的结果低 K 位只取决于低 K-c 位；右移 c 位取决于低 K+c 位。所以把读收窄到
// K 位再 zext 回去，低 K 位逐位不变，高位按第 2、4 条没有观察者。

bool isRegisterGlobalPointer(llvm::Value *value, llvm::GlobalVariable *global) {
  return value != nullptr && value->stripPointerCasts() == global;
}

// 从 start 走到 @global 下一次写为止，返回这段里被观察到的最高位 K。
// 返回 false 表示这个写入值不能安全收窄。
bool observedWidthUntilNextWrite(llvm::Instruction *start,
                                 llvm::GlobalVariable *global,
                                 unsigned writeWidth, unsigned &observedWidth) {
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> visited;
  llvm::SmallVector<std::pair<llvm::BasicBlock *, llvm::Instruction *>, 16>
      worklist;
  worklist.push_back({start->getParent(), start});
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.back().first;
    llvm::Instruction *inst = worklist.back().second;
    worklist.pop_back();
    if (!visited.insert(block).second) {
      continue;
    }
    while (inst != nullptr) {
      llvm::Instruction *next = inst->getNextNode();
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
        if (std::optional<NativeRegisterPartialReadInfo> read =
                parseNativeRegisterPartialRead(*call)) {
          if (read->Global == global) {
            unsigned upper = static_cast<unsigned>(read->BitOffset) +
                             static_cast<unsigned>(read->ReadWidth);
            if (upper > writeWidth) {
              return false; // 观察到了本次写之外的位（整寄存器读一类）
            }
            observedWidth = std::max(observedWidth, upper);
          }
          inst = next;
          continue;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> write =
                parseNativeRegisterPartialWrite(*call)) {
          if (write->Global == global) {
            break; // 值被下一次写覆盖，观察区间结束
          }
          inst = next;
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        bool harmless =
            callee != nullptr &&
            (callee->isIntrinsic() ||
             callee->getName().starts_with("notdec."));
        if (!harmless) {
          return false; // 未知调用可能把该寄存器当参数读走
        }
        inst = next;
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        if (isRegisterGlobalPointer(store->getPointerOperand(), global)) {
          break; // 整寄存器写，观察区间结束
        }
        inst = next;
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
        if (isRegisterGlobalPointer(load->getPointerOperand(), global)) {
          return false; // 整寄存器 load
        }
        inst = next;
        continue;
      }
      if (inst->isTerminator()) {
        if (llvm::isa<llvm::ReturnInst>(inst) ||
            llvm::isa<llvm::UnreachableInst>(inst) ||
            llvm::isa<llvm::ResumeInst>(inst)) {
          return false; // 值还活着就离开函数，算逃逸
        }
        for (llvm::BasicBlock *successor : llvm::successors(block)) {
          worklist.push_back({successor, &successor->front()});
        }
        break;
      }
      for (llvm::Use &operand : inst->operands()) {
        if (isRegisterGlobalPointer(operand.get(), global)) {
          return false; // 该寄存器以别的形式参与运算
        }
      }
      inst = next;
    }
  }
  return true;
}

// 支持的收窄宽度：只认 8/16/32，别的宽度交给更靠后的分析，这里不发明新读法。
bool isSupportedReadWidth(unsigned width) {
  return width == 8 || width == 16 || width == 32;
}

// 反向 use-def：needed 表示"这个值的低 needed 位必须正确"。
// traversed 收集走过的所有指令（含边界），targets 收集要收窄的寄存器读。
bool collectNarrowableReads(
    llvm::Value *root, unsigned neededWidth, llvm::Instruction *anchorWrite,
    llvm::SmallPtrSetImpl<llvm::Instruction *> &traversed,
    llvm::SmallVectorImpl<std::pair<llvm::CallInst *, unsigned>> &targets) {
  llvm::SmallVector<std::pair<llvm::Value *, unsigned>, 16> worklist;
  worklist.push_back({root, neededWidth});
  while (!worklist.empty()) {
    llvm::Value *value = worklist.back().first;
    unsigned needed = worklist.back().second;
    worklist.pop_back();
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr || needed == 0) {
      continue; // 常量、参数，或者不需要任何位
    }
    if (!traversed.insert(inst).second) {
      continue; // 已经走过：第一次的宽度更保守，够用
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst);
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(inst)) {
      std::optional<NativeRegisterPartialReadInfo> read =
          parseNativeRegisterPartialRead(*call);
      if (read) {
        if (needed < read->ReadWidth) {
          targets.push_back({call, needed});
        }
        continue; // 链底就是它，继续往回只是寄存器历史，这里不做
      }
      continue; // 调用结果：边界
    }
    if (binary == nullptr) {
      continue; // load、比较、select、类型转换以外的指令：边界
    }
    unsigned resultWidth = binary->getType()->isIntegerTy()
                               ? binary->getType()->getIntegerBitWidth()
                               : 0;
    if (resultWidth == 0) {
      continue;
    }
    needed = std::min(needed, resultWidth);
    auto pushOperand = [&](llvm::Value *operand, unsigned operandNeeded) {
      unsigned operandWidth =
          operand->getType()->isIntegerTy()
              ? operand->getType()->getIntegerBitWidth()
              : 0;
      if (operandWidth == 0) {
        return;
      }
      worklist.push_back({operand, std::min(operandNeeded, operandWidth)});
    };
    switch (binary->getOpcode()) {
    case llvm::Instruction::Add:
    case llvm::Instruction::Sub:
    case llvm::Instruction::Mul:
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
      for (llvm::Value *operand : binary->operands()) {
        pushOperand(operand, needed);
      }
      break;
    case llvm::Instruction::Shl: {
      auto *amount = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (amount == nullptr || amount->getValue().uge(64)) {
        break; // 变量移位：边界
      }
      unsigned shift = static_cast<unsigned>(amount->getZExtValue());
      pushOperand(binary->getOperand(0), shift < needed ? needed - shift : 0);
      break;
    }
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr: {
      auto *amount = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (amount == nullptr || amount->getValue().uge(64)) {
        break; // 变量移位：边界
      }
      unsigned shift = static_cast<unsigned>(amount->getZExtValue());
      pushOperand(binary->getOperand(0), needed + shift);
      break;
    }
    case llvm::Instruction::ZExt:
    case llvm::Instruction::SExt:
    case llvm::Instruction::Trunc:
      pushOperand(binary->getOperand(0), needed);
      break;
    default:
      break; // 除法、取模等：低 K 位不封闭，边界
    }
  }
  (void)anchorWrite;
  return true;
}

// 命中就按观察宽度收窄链上的寄存器读；任一条件不成立整体跳过。
bool narrowObservedReads(llvm::CallBase &valueWrite,
                         NativeRegisterPreSummaryPeepholeSummary &summary) {
  std::optional<NativeRegisterPartialWriteInfo> write =
      parseNativeRegisterPartialWrite(valueWrite);
  if (!write || write->BitOffset != 0 || write->WriteWidth < 8 ||
      write->WriteWidth > 32) {
    return false;
  }
  llvm::GlobalVariable *destination = write->Global;
  unsigned writeWidth = static_cast<unsigned>(write->WriteWidth);
  // 写回读 -> zext -> 整存：低位写零扩展的固定 IR 形态。
  auto *backRead =
      llvm::dyn_cast_or_null<llvm::CallInst>(valueWrite.getNextNode());
  auto *extend = llvm::dyn_cast_or_null<llvm::ZExtInst>(
      backRead != nullptr ? backRead->getNextNode() : nullptr);
  auto *materialize = llvm::dyn_cast_or_null<llvm::StoreInst>(
      extend != nullptr ? extend->getNextNode() : nullptr);
  if (backRead == nullptr || extend == nullptr || materialize == nullptr) {
    return false;
  }
  std::optional<NativeRegisterPartialReadInfo> back =
      parseNativeRegisterPartialRead(*backRead);
  if (!back || back->Global != destination || back->BitOffset != 0 ||
      back->ReadWidth != writeWidth) {
    return false;
  }
  if (extend->getOperand(0) != backRead ||
      materialize->getValueOperand() != extend ||
      !isRegisterGlobalPointer(materialize->getPointerOperand(), destination) ||
      !backRead->hasOneUse() || !extend->hasOneUse()) {
    return false;
  }
  llvm::Instruction *afterMaterialize = materialize->getNextNode();
  if (afterMaterialize == nullptr) {
    return false;
  }
  unsigned observedWidth = 0;
  if (!observedWidthUntilNextWrite(afterMaterialize, destination, writeWidth,
                                   observedWidth)) {
    return false;
  }
  if (observedWidth == 0 || observedWidth >= writeWidth) {
    return false; // 没人读，或者整个宽度都被观察，没什么可收窄
  }
  llvm::SmallPtrSet<llvm::Instruction *, 16> traversed;
  llvm::SmallVector<std::pair<llvm::CallInst *, unsigned>, 4> targets;
  if (!collectNarrowableReads(write->Value, observedWidth, &valueWrite,
                              traversed, targets)) {
    return false;
  }
  llvm::SmallVector<std::pair<llvm::CallInst *, unsigned>, 4> usable;
  for (auto &target : targets) {
    if (isSupportedReadWidth(target.second)) {
      usable.push_back(target);
    }
  }
  if (usable.empty()) {
    return false;
  }
  // 使用者闭包：被改动的值不能有链外的使用者。
  llvm::SmallPtrSet<llvm::Instruction *, 16> changed;
  llvm::SmallVector<llvm::Instruction *, 8> queue;
  for (auto &target : usable) {
    queue.push_back(target.first);
  }
  while (!queue.empty()) {
    llvm::Instruction *inst = queue.pop_back_val();
    if (!changed.insert(inst).second) {
      continue;
    }
    for (llvm::User *user : inst->users()) {
      if (user == &valueWrite) {
        continue;
      }
      auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
      if (userInst == nullptr || !traversed.contains(userInst)) {
        return false; // 链外还有人看这些值的高位
      }
      queue.push_back(userInst);
    }
  }
  // 改写：partial_read.iW -> partial_read.i{needed} + zext i{needed}->iW。
  llvm::Module *module = valueWrite.getModule();
  for (auto &target : usable) {
    llvm::CallInst *read = target.first;
    if (read->getParent() == nullptr) {
      continue;
    }
    std::optional<NativeRegisterPartialReadInfo> info =
        parseNativeRegisterPartialRead(*read);
    if (!info) {
      continue;
    }
    llvm::Function *narrowRead = getOrInsertNativeRegisterPartialRead(
        *module, info->Global->getType(),
        llvm::Type::getIntNTy(module->getContext(), target.second),
        info->FullWidth, target.second);
    llvm::IRBuilder<> builder(read);
    llvm::CallInst *narrow = builder.CreateCall(
        narrowRead,
        {info->Global,
         llvm::ConstantInt::get(llvm::Type::getInt64Ty(module->getContext()),
                                info->BitOffset)});
    if (llvm::MDNode *metadata = read->getMetadata("notdec.register.access")) {
      narrow->setMetadata("notdec.register.access", metadata);
    }
    llvm::Value *extended = builder.CreateZExt(narrow, read->getType());
    std::string name = read->getName().str();
    read->replaceAllUsesWith(extended);
    read->eraseFromParent();
    if (!name.empty()) {
      extended->setName(name);
    }
    ++summary.ByteIndexRewrites;
  }
  return true;
}

// ===== 死标志位生成消除（lifter 自己发的标志位，不是编译器模式） =====
//
// 提升器给每条算术操作都生成 CF/OF/SF/ZF/PF 标志位（p-code 的 flag 输出），但机器码里
// 很多标志位根本没被读过（GCC 不会为死标志位生成 setcc/分支）。这些计算会连带读
// 寄存器，把"读了但没人看"的位记进入口依赖。这里只认这一条逻辑：
//   flag store 到下一次同 flag 的写、调用或函数出口之间没有任何读 → 死，
//   连同它现在没人用的计算链（含链底读寄存器的那次 partial_read）一起删掉。
// 活的标志位（后面有分支读它）原样保留。

bool isArithmeticFlagGlobal(llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return false;
  }
  llvm::StringRef name = global->getName();
  return name == "CF" || name == "OF" || name == "SF" || name == "ZF" ||
         name == "PF";
}

// 这个 flag store 之后有没有人读（有读就是活的）。
bool flagValueIsRead(llvm::StoreInst &store, llvm::GlobalVariable *global) {
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> visited;
  llvm::SmallVector<std::pair<llvm::BasicBlock *, llvm::Instruction *>, 16>
      worklist;
  worklist.push_back({store.getParent(), store.getNextNode()});
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.back().first;
    llvm::Instruction *inst = worklist.back().second;
    worklist.pop_back();
    if (!visited.insert(block).second) {
      continue;
    }
    while (inst != nullptr) {
      llvm::Instruction *next = inst->getNextNode();
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
        if (isRegisterGlobalPointer(load->getPointerOperand(), global)) {
          return true;  // 有人读这个标志位
        }
      } else if (auto *other = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        if (isRegisterGlobalPointer(other->getPointerOperand(), global)) {
          break;  // 被重新定义，这条路径结束
        }
      } else if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
        llvm::Function *callee = call->getCalledFunction();
        bool keepsFlag =
            callee != nullptr &&
            (callee->isIntrinsic() || callee->getName().starts_with("notdec."));
        if (!keepsFlag) {
          break;  // 真实调用按 ABI 清标志位，之后与本 store 无关
        }
      }
      if (inst->isTerminator()) {
        if (llvm::isa<llvm::ReturnInst>(inst) ||
            llvm::isa<llvm::UnreachableInst>(inst) ||
            llvm::isa<llvm::ResumeInst>(inst)) {
          break;  // 走到函数出口还没有读，这条路径结束
        }
        for (llvm::BasicBlock *successor : llvm::successors(block)) {
          worklist.push_back({successor, &successor->front()});
        }
        break;
      }
      inst = next;
    }
  }
  return false;
}

// 链路节点能不能跟着删：读写寄存器的 helper、纯运算和 intrinsic 可以；
// store / 真实调用 / partial_write / 终结指令不行。
bool isRemovableFlagChainNode(llvm::Instruction &inst) {
  if (inst.isTerminator() || llvm::isa<llvm::StoreInst>(inst)) {
    return false;
  }
  auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (call == nullptr) {
    return true;
  }
  llvm::Function *callee = call->getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  if (callee->isIntrinsic()) {
    return true;
  }
  llvm::StringRef name = callee->getName();
  if (!name.starts_with("notdec.")) {
    return false;
  }
  return !name.starts_with("notdec.partial_write.");
}

// 删掉死 store 和它现在没人用的计算链；链上还有别的使用者的节点保留。
void eraseDeadFlagValue(llvm::Instruction *root,
                        NativeRegisterPreSummaryPeepholeSummary &summary) {
  llvm::SmallVector<llvm::Instruction *, 16> pending;
  pending.push_back(root);
  while (!pending.empty()) {
    llvm::Instruction *inst = pending.pop_back_val();
    if (inst->getParent() == nullptr || !inst->use_empty()) {
      continue;
    }
    for (llvm::Use &operand : inst->operands()) {
      auto *operandInst = llvm::dyn_cast<llvm::Instruction>(operand.get());
      if (operandInst != nullptr && isRemovableFlagChainNode(*operandInst)) {
        pending.push_back(operandInst);
      }
    }
    inst->eraseFromParent();
    ++summary.DeadFlagValuesRemoved;
  }
}

} // namespace

// 消掉零扩展链：`partial_write.i<s>w(@G, v, off)` → `partial_read.i<s>w(@G,
// off)` → `zext` → `store <full> @G`。整条链的净效果是 `G = zext(v)`（低位写 +
// 回读 + 零扩展 + 整存），中间"只定义了低 s 位"的状态在四条指令之间没有观察者，
// 所以写和回读可以一起删掉、把 zext 的源换成 v。
//
// 这条形态是 x86-64 32 位写零扩展的固定落法（hexx64 上 98.3% 的
// partial_write.i64.i32），删掉它们能让 summary 直接看到全宽 store，少两个
// 寄存器访问事件。
bool collapseZeroExtensionMaterialization(
    llvm::CallBase &valueWrite,
    NativeRegisterPreSummaryPeepholeSummary &summary) {
  std::optional<NativeRegisterPartialWriteInfo> write =
      parseNativeRegisterPartialWrite(valueWrite);
  if (!write || write->Global == nullptr || write->Value == nullptr ||
      write->WriteWidth == 0 || write->WriteWidth >= write->FullWidth) {
    return false;
  }
  llvm::GlobalVariable *destination = write->Global;
  auto *backRead = llvm::dyn_cast_or_null<llvm::CallInst>(
      valueWrite.getNextNode());
  auto *extend = llvm::dyn_cast_or_null<llvm::ZExtInst>(
      backRead != nullptr ? backRead->getNextNode() : nullptr);
  auto *materialize = llvm::dyn_cast_or_null<llvm::StoreInst>(
      extend != nullptr ? extend->getNextNode() : nullptr);
  if (backRead == nullptr || extend == nullptr || materialize == nullptr) {
    return false;
  }
  std::optional<NativeRegisterPartialReadInfo> back =
      parseNativeRegisterPartialRead(*backRead);
  if (!back || back->Global != destination ||
      back->BitOffset != write->BitOffset ||
      back->ReadWidth != write->WriteWidth) {
    return false;
  }
  if (extend->getOperand(0) != backRead ||
      materialize->getValueOperand() != extend ||
      !isRegisterGlobalPointer(materialize->getPointerOperand(), destination)) {
    return false;
  }
  if (materialize->isVolatile() || materialize->isAtomic() ||
      !backRead->hasOneUse() || !extend->hasOneUse()) {
    return false;
  }
  auto *registerType =
      llvm::dyn_cast<llvm::IntegerType>(destination->getValueType());
  auto *valueType = llvm::dyn_cast<llvm::IntegerType>(write->Value->getType());
  if (registerType == nullptr || valueType == nullptr ||
      registerType->getBitWidth() != write->FullWidth ||
      valueType->getBitWidth() != write->WriteWidth ||
      extend->getType() != registerType) {
    return false;
  }
  extend->setOperand(0, write->Value);
  backRead->eraseFromParent();
  valueWrite.eraseFromParent();
  ++summary.ZeroExtensionCollapsed;
  return true;
}

uint64_t collapseZeroExtensionMaterializations(
    llvm::Module &module,
    NativeRegisterPreSummaryPeepholeSummary &summary) {
  llvm::SmallVector<llvm::WeakVH, 64> candidates;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && parseNativeRegisterPartialWrite(*call)) {
        candidates.emplace_back(call);
      }
    }
  }
  uint64_t before = summary.ZeroExtensionCollapsed;
  for (llvm::WeakVH &handle : candidates) {
    auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(handle);
    if (call == nullptr || call->getParent() == nullptr) {
      continue;
    }
    (void)collapseZeroExtensionMaterialization(*call, summary);
  }
  return summary.ZeroExtensionCollapsed - before;
}

// ===== 同块寄存器常量前递 + 预检查分支折叠 =====
//
// 提升器把寄存器写成 global store、读成 global load。同一基本块里
// `store <常量>, @REG` 之后再 `load @REG` 很常见，最典型的是 `repz cmpsb` 的
// 展开：`store N, @RCX; %RCX.old = load @RCX; icmp eq %RCX.old, 0; br 出口/循环`。
// N>0 时"跳过循环"那条边不可行，但 Summary 没有寄存器常量传播，会把出口块的
// flag load 记成入口读，再经 callee(MayUseEntry)→caller 反向边扩散成假的活跃性
// （hexx64 的 CF/ZF 整张活跃性图都来自这里，见
// logs/20261128-01-native-register-store-forward-plan.md）。这里把同块、中间
// 没有写/call 的常量 store 前递到 load，再由常量折叠把分支折掉。
//
// 只做常量：常量替换不引入新的值依赖，也不需要 ABI/callee-saved 模型；非恒定
// 值的前递会改变 Summary 看到的"寄存器读"证据，留作单独评估。

bool isRegisterReadOnlyCall(const llvm::CallBase &call) {
  if (parseNativeRegisterPartialRead(call)) {
    return true;
  }
  llvm::Function *callee = call.getCalledFunction();
  return callee != nullptr && callee->isIntrinsic();
}

void forwardConstantRegisterStores(
    llvm::Module &module, NativeRegisterPreSummaryPeepholeSummary &summary) {
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      llvm::DenseMap<llvm::GlobalVariable *, llvm::ConstantInt *> constants;
      llvm::SmallVector<llvm::LoadInst *, 8> forwarded;
      for (llvm::Instruction &inst : llvm::make_early_inc_range(block)) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*call);
          if (write && write->Global != nullptr) {
            constants.erase(write->Global);
            continue;
          }
          if (isRegisterReadOnlyCall(*call)) {
            continue;
          }
          // 真实调用（内部/外部/间接）按 ABI 都可能改写寄存器，整张表作废。
          constants.clear();
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts());
          if (global == nullptr ||
              global->getMetadata("notdec.register") == nullptr) {
            continue;
          }
          // RSP 归栈帧分析，不参与这里的前递。
          if (global->getName() == "RSP" || store->isVolatile() ||
              store->isAtomic()) {
            constants.erase(global);
            continue;
          }
          auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
          if (constant == nullptr ||
              constant->getType() != global->getValueType()) {
            constants.erase(global);
            continue;
          }
          constants[global] = constant;
          continue;
        }
        auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
        if (load == nullptr || load->isVolatile() || load->isAtomic()) {
          continue;
        }
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global == nullptr ||
            global->getMetadata("notdec.register") == nullptr ||
            load->getType() != global->getValueType()) {
          continue;
        }
        auto it = constants.find(global);
        if (it == constants.end()) {
          continue;
        }
        load->replaceAllUsesWith(it->second);
        forwarded.push_back(load);
        ++summary.ConstantStoreLoadForwards;
      }
      for (llvm::LoadInst *load : forwarded) {
        load->eraseFromParent();
      }
    }
  }
}

bool hasIndirectControlFlow(const llvm::Function &function) {
  for (const llvm::BasicBlock &block : function) {
    const llvm::Instruction *terminator = block.getTerminator();
    if (terminator != nullptr &&
        (llvm::isa<llvm::IndirectBrInst>(terminator) ||
         llvm::isa<llvm::CallBrInst>(terminator))) {
      return true;
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    for (const llvm::Use &operand : inst.operands()) {
      if (llvm::isa<llvm::BlockAddress>(operand.get())) {
        return true;
      }
    }
  }
  return false;
}

void foldConstantBranches(llvm::Module &module,
                          NativeRegisterPreSummaryPeepholeSummary &summary) {
  const llvm::DataLayout &layout = module.getDataLayout();
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    // 前递后 `icmp eq <常量>, 0` 这类纯常量运算先折掉，ConstantFoldTerminator
    // 才能直接看到常量条件。程序序扫描一次即可：SSA 里操作数总在定义之后，
    // 链上前一条折完，后一条在同一次扫描里就能折。
    for (llvm::Instruction &inst :
         llvm::make_early_inc_range(llvm::instructions(function))) {
      if (!llvm::isa<llvm::ICmpInst>(inst) || inst.getNumOperands() == 0 ||
          inst.mayHaveSideEffects()) {
        continue;
      }
      bool allConstant = true;
      for (llvm::Value *operand : inst.operands()) {
        if (!llvm::isa<llvm::Constant>(operand)) {
          allConstant = false;
          break;
        }
      }
      if (!allConstant) {
        continue;
      }
      llvm::Constant *folded =
          llvm::ConstantFoldInstruction(&inst, layout, nullptr);
      if (folded == nullptr || folded->getType() != inst.getType()) {
        continue;
      }
      inst.replaceAllUsesWith(folded);
      inst.eraseFromParent();
    }
    for (llvm::BasicBlock &block : function) {
      if (llvm::ConstantFoldTerminator(&block, /*DeleteDeadConditions=*/false)) {
        ++summary.ConstantBranchesFolded;
      }
    }
    // 折分支一般不会制造新的不可达块（预检查的出口块还有循环回边），但通用的
    // 常量分支折叠会；带间接跳转/blockaddress 的函数跳过，避免删掉真实跳转目标。
    if (hasIndirectControlFlow(function)) {
      continue;
    }
    unsigned before = function.size();
    (void)llvm::removeUnreachableBlocks(function);
    summary.UnreachableBlocksRemoved += before - function.size();
  }
}

// ===== 8/16 位写 + 宽位运算：按段拆分（setcc + and 族） =====
//
// x86 的 8/16 位写只覆盖寄存器低位，高位保留旧值。提升器把
//
//   setne %r8b          ; partial_write.i64.i8  @R8, %b, 0
//   and   %r11d, %r8d   ; %r8d  = partial_read.i64.i32(@R8, 0)
//                       ; %r11d = partial_read.i64.i32(@R11, 0)
//                       ; %and  = and i32 %r8d, %r11d
//                       ; partial_write.i64.i32 @R8, %and, 0
//                       ; partial_write.i64.i32 @R8, 0, 32
//   test  %r8b, %r8b    ; 只有低 8 位有消费者
//
// 落成上面的形态。高 24 位是"两个保留位段相与"的值，但它和低 8 位挤在同一个
// i32 值里：值层的 demanded bits 与寄存器层的写观察位都只能按整条 i32 算，
// "低 8 位有人读"于是让高 24 位的读也活下来，再沿返回槽/形参扩散（hexx64 的
// R8/R9/R10/R11 中段活跃性主要来自这里，见
// logs/20261129-05-native-setcc-and-segment-split-plan.md）。
//
// and/or/xor 逐位独立（`(hi:lo) op (hi':lo') == (hi op hi'):(lo op lo')`），
// 所以可以按段拆成互相独立的读、运算和写：每段一条 partial_write，写观察位
// 按段生效，没人读的段自然被删。
//
// 判据（只认能静默证明的形态，不做跨块支配分析）：
// - op 是 and/or/xor，整数宽度 W ∈ {16,32,64}；
// - 至少一个操作数是覆盖 [0,W) 的寄存器读（partial_read.i64.iW @G,0 或整宽 load @G）；
// - 该寄存器在同一基本块里、op 之前最近一次写是低位前缀写 [0,k)，0<k<W；
//   拆点取各操作数 k 的并集；
// - op 结果只允许一个使用者：同宽、偏移 0 的 partial_write（低 32 位写；
//   W==32 时清零高 32 位的那条常量写是另一条指令，不受影响）。
//
// 非寄存器操作数（计算出的值）用 trunc / lshr+trunc 取段，对任意整数都成立。

bool isIntegerBitwiseOp(const llvm::BinaryOperator &op) {
  if (!op.getType()->isIntegerTy()) {
    return false;
  }
  switch (op.getOpcode()) {
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
    return true;
  default:
    return false;
  }
}

llvm::GlobalVariable *
peepholeRegisterGlobal(llvm::Value *pointer) {
  if (pointer == nullptr) {
    return nullptr;
  }
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(pointer->stripPointerCasts());
  if (global == nullptr || global->getMetadata("notdec.register") == nullptr) {
    return nullptr;
  }
  return global;
}

// 只拆通用整数寄存器的段：标志位、段基址、x87 窗口和向量窗口各有自己的
// 部分写模型（isAbiBoundaryZeroRegister / x87 窗口 / float lane），不能按
// GPR 的"低位前缀写"规则拆。
bool isSplittableRegisterGlobal(llvm::GlobalVariable *global) {
  if (global == nullptr || global->getMetadata("notdec.register") == nullptr) {
    return false;
  }
  if (llvm::dyn_cast<llvm::IntegerType>(global->getValueType()) == nullptr) {
    return false;
  }
  llvm::StringRef name = global->getName();
  static const char *const Excluded[] = {"AF",  "CF", "DF", "OF",
                                         "PF",  "SF", "ZF", "FS_OFFSET",
                                         "GS_OFFSET"};
  for (const char *excluded : Excluded) {
    if (name == excluded) {
      return false;
    }
  }
  return !name.starts_with("ST") && !name.starts_with("XMM") &&
         !name.starts_with("YMM") && !name.starts_with("ZMM") &&
         !name.starts_with("xmmTmp");
}

llvm::Value *sliceInteger(llvm::IRBuilder<> &builder, llvm::Value *value,
                          unsigned bitOffset, unsigned width) {
  llvm::Type *type = llvm::Type::getIntNTy(builder.getContext(), width);
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    llvm::APInt bits = constant->getValue();
    if (bitOffset != 0) {
      bits = bits.lshr(bitOffset);
    }
    return llvm::ConstantInt::get(type, bits.trunc(width));
  }
  if (bitOffset == 0) {
    return value->getType() == type ? value
                                    : builder.CreateTrunc(value, type);
  }
  llvm::Value *shifted = builder.CreateLShr(
      value, llvm::ConstantInt::get(value->getType(), bitOffset));
  return builder.CreateTrunc(shifted, type);
}

uint64_t splitWideBitwiseRegisterOps(
    llvm::Module &module, NativeRegisterPreSummaryPeepholeSummary &summary) {
  struct SplitSite {
    llvm::BinaryOperator *Op = nullptr;
    llvm::CallBase *Write = nullptr;
    NativeRegisterPartialWriteInfo WriteInfo;
    llvm::SmallVector<std::pair<unsigned, unsigned>, 4> Segments;
  };
  uint64_t splitSites = 0;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      // 本块里"值 -> 寄存器读 (global, readWidth)"。只认同块、op 之前的读。
      llvm::DenseMap<llvm::Value *,
                     std::pair<llvm::GlobalVariable *, unsigned>>
          reads;
      // 同块的"低位前缀"宽度：寄存器 [0,k) 由最近一次写定义。
      llvm::DenseMap<llvm::GlobalVariable *, unsigned> lowPrefix;
      llvm::SmallVector<SplitSite, 4> sites;
      // 第一遍只收集（不删指令），保证遍历迭代器稳定。
      for (llvm::Instruction &inst : block) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          if (std::optional<NativeRegisterPartialReadInfo> read =
                  parseNativeRegisterPartialRead(*call)) {
            if (isSplittableRegisterGlobal(read->Global)) {
              reads[call] = {read->Global, read->ReadWidth};
            }
            continue;
          }
          if (std::optional<NativeRegisterPartialWriteInfo> write =
                  parseNativeRegisterPartialWrite(*call)) {
            if (write->BitOffset == 0) {
              lowPrefix[write->Global] = write->WriteWidth;
            }
            continue;
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          llvm::GlobalVariable *global =
              peepholeRegisterGlobal(store->getPointerOperand());
          auto *type = llvm::dyn_cast<llvm::IntegerType>(
              store->getValueOperand()->getType());
          if (global != nullptr && type != nullptr) {
            lowPrefix[global] = type->getBitWidth();
          }
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          llvm::GlobalVariable *global =
              peepholeRegisterGlobal(load->getPointerOperand());
          auto *type = llvm::dyn_cast<llvm::IntegerType>(load->getType());
          auto *globalType =
              global != nullptr
                  ? llvm::dyn_cast<llvm::IntegerType>(global->getValueType())
                  : nullptr;
          if (global != nullptr && type != nullptr && globalType != nullptr &&
              type == globalType && isSplittableRegisterGlobal(global)) {
            reads[load] = {global, type->getBitWidth()};
          }
          continue;
        }
        auto *op = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
        if (op == nullptr || !isIntegerBitwiseOp(*op)) {
          continue;
        }
        // 第一版只拆 and：setcc(布尔物化)+and 的目标形态就是 and。or/xor 在这批
        // 二进制里多是"逐字节合并"（or %dl,%al），高段在拆分前被值层宽度窄化
        // 直接丢掉了（高位保持入口值、不建通道）；拆开后高段变成显式定义，
        // 会把中段通道推进接口，在 clobber 来源的调用点落成 unknown。or/xor
        // 等 and 的收益和接口代价量清楚后再开。
        if (op->getOpcode() != llvm::Instruction::And) {
          continue;
        }
        auto *opType = llvm::dyn_cast<llvm::IntegerType>(op->getType());
        unsigned width = opType->getBitWidth();
        if (width < 16 || width > 64) {
          continue;
        }
        ++summary.BitwiseSplitCandidates;
        llvm::SmallVector<unsigned, 4> boundaries;
        for (llvm::Value *operand : op->operands()) {
          auto readIt = reads.find(operand);
          if (readIt == reads.end() || readIt->second.second != width) {
            continue;
          }
          unsigned prefix = lowPrefix.lookup(readIt->second.first);
          if (prefix == 0 || prefix >= width) {
            continue;
          }
          if (std::find(boundaries.begin(), boundaries.end(), prefix) ==
              boundaries.end()) {
            boundaries.push_back(prefix);
          }
        }
        if (boundaries.empty() || !op->hasOneUse()) {
          continue;
        }
        auto *writeCall = llvm::dyn_cast_or_null<llvm::CallBase>(
            llvm::dyn_cast<llvm::Instruction>(op->user_back()));
        if (writeCall == nullptr) {
          continue;
        }
        std::optional<NativeRegisterPartialWriteInfo> writeInfo =
            parseNativeRegisterPartialWrite(*writeCall);
        if (!writeInfo || writeInfo->BitOffset != 0 ||
            writeInfo->WriteWidth != width || writeInfo->Value != op ||
            !isSplittableRegisterGlobal(writeInfo->Global)) {
          continue;
        }
        std::sort(boundaries.begin(), boundaries.end());
        SplitSite site;
        site.Op = op;
        site.Write = writeCall;
        site.WriteInfo = *writeInfo;
        unsigned segmentOffset = 0;
        for (unsigned boundary : boundaries) {
          if (boundary > segmentOffset) {
            site.Segments.emplace_back(segmentOffset,
                                       boundary - segmentOffset);
          }
          segmentOffset = boundary;
        }
        site.Segments.emplace_back(segmentOffset, width - segmentOffset);
        if (site.Segments.size() < 2) {
          continue;
        }
        sites.push_back(std::move(site));
      }
      // 第二遍改写 + 删旧指令（此时不再遍历，迭代器已失效也无所谓）。
      for (SplitSite &site : sites) {
        llvm::BinaryOperator *op = site.Op;
        llvm::CallBase *writeCall = site.Write;
        const NativeRegisterPartialWriteInfo &writeInfo = site.WriteInfo;
        if (op->getParent() == nullptr || writeCall->getParent() == nullptr) {
          continue;
        }
        unsigned width = op->getType()->getIntegerBitWidth();
        llvm::SmallVector<llvm::Value *, 2> originalOperands;
        for (llvm::Use &use : op->operands()) {
          originalOperands.push_back(use.get());
        }
        llvm::IRBuilder<> builder(writeCall);
        std::map<std::tuple<llvm::GlobalVariable *, unsigned, unsigned>,
                 llvm::Value *>
            readCache;
        for (const auto &[segOffset, segWidth] : site.Segments) {
          llvm::SmallVector<llvm::Value *, 2> operands;
          for (llvm::Value *operand : originalOperands) {
            auto readIt = reads.find(operand);
            if (readIt != reads.end() && readIt->second.second == width) {
              llvm::GlobalVariable *global = readIt->second.first;
              if (segOffset == 0 && segWidth == width) {
                operands.push_back(operand);
                continue;
              }
              auto key = std::make_tuple(global, segOffset, segWidth);
              auto cached = readCache.find(key);
              if (cached != readCache.end()) {
                operands.push_back(cached->second);
                continue;
              }
              llvm::Function *narrowRead =
                  getOrInsertNativeRegisterPartialRead(
                      module, global->getType(),
                      llvm::Type::getIntNTy(module.getContext(), segWidth),
                      writeInfo.FullWidth, segWidth);
              llvm::CallInst *narrow =
                  builder.CreateCall(narrowRead,
                                     {global, builder.getInt64(segOffset)});
              if (auto *readInst = llvm::dyn_cast<llvm::Instruction>(operand)) {
                if (llvm::MDNode *metadata =
                        readInst->getMetadata("notdec.register.access")) {
                  narrow->setMetadata("notdec.register.access", metadata);
                }
              }
              readCache.emplace(key, narrow);
              operands.push_back(narrow);
              continue;
            }
            operands.push_back(
                sliceInteger(builder, operand, segOffset, segWidth));
          }
          llvm::Value *result = nullptr;
          switch (op->getOpcode()) {
          case llvm::Instruction::And:
            result = builder.CreateAnd(operands[0], operands[1]);
            break;
          case llvm::Instruction::Or:
            result = builder.CreateOr(operands[0], operands[1]);
            break;
          default:
            result = builder.CreateXor(operands[0], operands[1]);
            break;
          }
          llvm::Function *partialWrite =
              getOrInsertNativeRegisterPartialWrite(
                  module, writeInfo.Global->getType(),
                  llvm::Type::getIntNTy(module.getContext(), segWidth),
                  writeInfo.FullWidth, segWidth);
          llvm::CallInst *segmentWrite = builder.CreateCall(
              partialWrite, {writeInfo.Global, result,
                             builder.getInt64(segOffset)});
          if (llvm::MDNode *metadata =
                  writeCall->getMetadata("notdec.register.access")) {
            segmentWrite->setMetadata("notdec.register.access", metadata);
          }
        }
        ++splitSites;
        summary.BitwiseSplitSegments += site.Segments.size();
        if (::getenv("NOTDEC_TRACE_SPLIT") != nullptr) {
          llvm::errs() << "SPLIT fn=" << function.getName()
                       << " dst=" << writeInfo.Global->getName()
                       << " width=" << width << " segments=";
          for (const auto &[off, len] : site.Segments) {
            llvm::errs() << off << '+' << len << ',';
          }
          llvm::errs() << "\n";
        }
        writeCall->eraseFromParent();
        op->eraseFromParent();
        // partial_read 是声明函数，未使用的 call 不会被 DCE 掉，显式删。
        for (llvm::Value *operand : originalOperands) {
          auto *readCall = llvm::dyn_cast_or_null<llvm::CallInst>(operand);
          if (readCall == nullptr || readCall->getParent() == nullptr ||
              !readCall->use_empty()) {
            continue;
          }
          if (parseNativeRegisterPartialRead(*readCall)) {
            readCall->eraseFromParent();
          }
        }
      }
    }
  }
  summary.BitwiseSplitSites += splitSites;
  return splitSites;
}

NativeRegisterPreSummaryPeepholeSummary
runNativeRegisterPreSummaryPeephole(llvm::Module &module,
                                    bool CollapseZeroExtension) {
  NativeRegisterPreSummaryPeepholeSummary summary;

  // 先做常量前递 + 预检查分支折叠：不做的话，`repz cmpsb` 的不可行出口边会让
  // 后面的死 flag store 判定和 Summary 的入口读归因都看到假路径。
  forwardConstantRegisterStores(module, summary);
  foldConstantBranches(module, summary);

  // 死标志位生成先做：后面下标收窄的区间检查才看得到干净的值图。反复扫到不动为止——
  // 删掉一条链后，前面那条 flag store 可能也变成死的。
  for (unsigned iteration = 0; iteration < 4; ++iteration) {
    llvm::SmallVector<llvm::WeakVH, 64> flagStores;
    for (llvm::Function &function : module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr) {
          continue;
        }
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            store->getPointerOperand()->stripPointerCasts());
        if (isArithmeticFlagGlobal(global)) {
          flagStores.emplace_back(store);
        }
      }
    }
    if (iteration == 0) {
      summary.FlagStoresSeen = flagStores.size();
    }
    unsigned removedThisRound = 0;
    for (llvm::WeakVH &handle : flagStores) {
      auto *store = llvm::dyn_cast_or_null<llvm::StoreInst>(handle);
      if (store == nullptr || store->getParent() == nullptr) {
        continue;
      }
      auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          store->getPointerOperand()->stripPointerCasts());
      if (global == nullptr || flagValueIsRead(*store, global)) {
        continue;
      }
      eraseDeadFlagValue(store, summary);
      ++summary.DeadFlagStoresRemoved;
      ++removedThisRound;
    }
    if (removedThisRound == 0) {
      break;
    }
  }
  llvm::SmallVector<llvm::LoadInst *, 64> loads;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        loads.push_back(load);
      }
    }
  }

  for (llvm::LoadInst *load : loads) {
    if (load->getParent() != nullptr) {
      (void)rewriteLoad(*load, summary);
    }
  }

  // 按观察宽度收窄寄存器读（见 narrowObservedReads 的注释）：switch 下标、字节自增自减、寄存器搬移。
  // 放在 rewriteLoad 之后：整寄存器 load + trunc 这时已经变成 partial_read。
  llvm::SmallVector<llvm::WeakVH, 64> indexWrites;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<NativeRegisterPartialWriteInfo> write =
          parseNativeRegisterPartialWrite(*call);
      if (write && write->BitOffset == 0 && write->WriteWidth >= 8 &&
          write->WriteWidth <= 32) {
        indexWrites.emplace_back(call);
      }
    }
  }
  for (llvm::WeakVH &handle : indexWrites) {
    auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(handle);
    if (call == nullptr || call->getParent() == nullptr) {
      continue;
    }
    ++summary.ByteIndexCandidates;
    if (!narrowObservedReads(*call, summary)) {
      ++summary.ByteIndexSkipped;
    }
  }

  // 放在按观察宽度收窄之后：narrowObservedReads 还要用"写 → 回读 → zext → 整存"
  // 这条形态算观察窗口；消冗余本身不改观察到的位。
  if (CollapseZeroExtension) {
    (void)collapseZeroExtensionMaterializations(module, summary);
  }

  // setcc(8/16 位写) + 宽位运算：按段拆开（见 splitWideBitwiseRegisterOps 的
  // 注释）。放在最后：前面的收窄/零扩展消冗余会改读的宽度和写回读，先让形态
  // 稳定再拆，拆完 summary 直接看到互相独立的段。
  (void)splitWideBitwiseRegisterOps(module, summary);
  return summary;
}

void printNativeRegisterPreSummaryPeepholeSummary(
    const NativeRegisterPreSummaryPeepholeSummary &summary,
    llvm::raw_ostream &os) {
  os << "Native register pre-summary peephole: full_loads="
     << summary.FullRegisterLoadsSeen << " rewrites=" << summary.Rewrites
     << " direct_trunc=" << summary.DirectTruncRewrites
     << " shift_trunc=" << summary.ShiftTruncRewrites
     << " multi_use_skipped=" << summary.MultiUseLoadsSkipped
     << " byte_index_candidates=" << summary.ByteIndexCandidates
     << " byte_index_rewrites=" << summary.ByteIndexRewrites
     << " byte_index_skipped=" << summary.ByteIndexSkipped
     << " flag_stores=" << summary.FlagStoresSeen
     << " dead_flag_stores=" << summary.DeadFlagStoresRemoved
     << " dead_flag_values=" << summary.DeadFlagValuesRemoved
     << " constant_store_load_forwards="
     << summary.ConstantStoreLoadForwards
     << " constant_branches_folded=" << summary.ConstantBranchesFolded
     << " unreachable_blocks_removed=" << summary.UnreachableBlocksRemoved
     << " zero_extension_collapsed=" << summary.ZeroExtensionCollapsed
     << " bitwise_split_candidates=" << summary.BitwiseSplitCandidates
     << " bitwise_split_sites=" << summary.BitwiseSplitSites
     << " bitwise_split_segments=" << summary.BitwiseSplitSegments << '\n';
}

} // namespace notdec::bin2llvm
