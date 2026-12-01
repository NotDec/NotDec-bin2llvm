#include "notdec-bin2llvm/passes/register/NativeRegisterBoundaryMaterialize.h"

#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <set>
#include <string>
#include <vector>

namespace notdec::bin2llvm {

namespace {

bool isFullRange(const NativeRegisterBoundaryInfo &info,
                 llvm::GlobalVariable *global) {
  auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
  return info.BitOffset == 0 && type != nullptr &&
         type->getBitWidth() == info.BitWidth;
}

void attachAccessMetadata(llvm::Instruction &inst,
                          const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                          llvm::GlobalVariable *global) {
  auto it = units.find(global);
  if (it == units.end()) {
    return;
  }
  inst.setMetadata("notdec.register.access",
                   registerAccessNode(inst.getContext(), it->second));
}

// 读一个 (REG, off, W)：整寄存器用 load，否则 partial_read。
llvm::Value *createRegisterRead(llvm::IRBuilder<> &builder,
                                const NativeRegisterBoundaryInfo &info,
                                const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  llvm::GlobalVariable *global = info.Global;
  llvm::Type *rangeType = llvm::IntegerType::get(builder.getContext(),
                                                 info.BitWidth);
  llvm::Value *read = nullptr;
  if (isFullRange(info, global)) {
    read = builder.CreateLoad(global->getValueType(), global);
  } else {
    auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
    if (type == nullptr) {
      return nullptr;
    }
    llvm::Function *callee = getOrInsertNativeRegisterPartialRead(
        *global->getParent(), global->getType(), rangeType,
        type->getBitWidth(), info.BitWidth);
    read = builder.CreateCall(
        callee, {global, builder.getInt64(info.BitOffset)});
  }
  attachAccessMetadata(*llvm::cast<llvm::Instruction>(read), units, global);
  return read;
}

bool createRegisterWrite(llvm::IRBuilder<> &builder,
                         const NativeRegisterBoundaryInfo &info,
                         llvm::Value *value,
                         const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  llvm::GlobalVariable *global = info.Global;
  if (value == nullptr || value->getType() !=
                              llvm::IntegerType::get(builder.getContext(),
                                                     info.BitWidth)) {
    return false;
  }
  if (isFullRange(info, global) && value->getType() == global->getValueType()) {
    auto *store = builder.CreateStore(value, global);
    attachAccessMetadata(*store, units, global);
    return true;
  }
  auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
  if (type == nullptr) {
    return false;
  }
  llvm::Function *callee = getOrInsertNativeRegisterPartialWrite(
      *global->getParent(), global->getType(), value->getType(),
      type->getBitWidth(), info.BitWidth);
  auto *call = builder.CreateCall(
      callee, {global, value, builder.getInt64(info.BitOffset)});
  attachAccessMetadata(*call, units, global);
  return true;
}

// 值是否"纯入口派生"：整条链只由入口节点和位运算/phi 组成。这类值在原 IR
// 里没有对应的调用前 store（寄存器从入口带过来），回放时不能凭空造一条本地写，
// 否则旧流程会把它当成 LocalDefinition 实参证据。
bool isEntryDerived(llvm::Value *value, llvm::GlobalVariable *global) {
  llvm::SmallVector<llvm::Value *, 16> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  bool sawEntry = false;
  unsigned budget = 64;
  while (!worklist.empty() && budget-- != 0) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(current)) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (info && info->Kind == NativeRegisterBoundaryKind::Entry &&
          info->Global == global) {
        sawEntry = true;
        continue;
      }
      return false;
    }
    if (llvm::isa<llvm::Argument>(current) ||
        llvm::isa<llvm::Constant>(current)) {
      return false;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(current);
    if (inst == nullptr) {
      return false;
    }
    switch (inst->getOpcode()) {
    case llvm::Instruction::Trunc:
    case llvm::Instruction::ZExt:
    case llvm::Instruction::SExt:
    case llvm::Instruction::BitCast:
    case llvm::Instruction::Freeze:
      worklist.push_back(inst->getOperand(0));
      continue;
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::LShr:
    case llvm::Instruction::Shl:
      for (llvm::Value *operand : inst->operands()) {
        if (!llvm::isa<llvm::Constant>(operand)) {
          worklist.push_back(operand);
        }
      }
      continue;
    case llvm::Instruction::PHI:
      for (llvm::Value *incoming : inst->operand_values()) {
        worklist.push_back(incoming);
      }
      continue;
    default:
      return false;
    }
  }
  return sawEntry;
}

} // namespace

NativeRegisterBoundaryMaterializeSummary
runNativeRegisterBoundaryMaterialize(llvm::Module &module) {
  NativeRegisterBoundaryMaterializeSummary summary;
  std::map<llvm::GlobalVariable *, RegisterUnit> units =
      collectRegisterUnits(module);

  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    std::vector<llvm::CallInst *> exits;
    std::vector<llvm::CallInst *> callOuts;
    std::vector<llvm::CallInst *> callIns;
    std::vector<llvm::CallInst *> entries;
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
      case NativeRegisterBoundaryKind::Exit:
        exits.push_back(call);
        break;
      case NativeRegisterBoundaryKind::CallOut:
        callOuts.push_back(call);
        break;
      case NativeRegisterBoundaryKind::CallIn:
        callIns.push_back(call);
        break;
      case NativeRegisterBoundaryKind::Entry:
        entries.push_back(call);
        break;
      }
    }

    // 1) 出口锚点 -> ret 前的寄存器写。
    for (llvm::CallInst *call : exits) {
      auto info = parseNativeRegisterBoundary(*call);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(call);
      if (createRegisterWrite(builder, *info, info->Value, units)) {
        ++summary.Exits;
      }
      call->eraseFromParent();
    }

    // 2) call_out -> 调用后的寄存器读（pre 值的调用前写由 call_in 负责）。
    for (llvm::CallInst *call : callOuts) {
      auto info = parseNativeRegisterBoundary(*call);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(call);
      llvm::Value *read = createRegisterRead(builder, *info, units);
      if (read == nullptr) {
        continue;
      }
      call->replaceAllUsesWith(read);
      call->eraseFromParent();
      ++summary.CallOuts;
    }

    // 3) call_in -> 调用前的寄存器写（纯入口值跳过）。
    for (llvm::CallInst *call : callIns) {
      auto info = parseNativeRegisterBoundary(*call);
      if (!info) {
        continue;
      }
      if (isEntryDerived(info->Value, info->Global)) {
        ++summary.EntryPreStoresSkipped;
        call->eraseFromParent();
        continue;
      }
      llvm::IRBuilder<> builder(call);
      if (createRegisterWrite(builder, *info, info->Value, units)) {
        ++summary.CallIns;
      }
      call->eraseFromParent();
    }

    // 4) entry -> 函数入口的寄存器读。
    for (llvm::CallInst *call : entries) {
      auto info = parseNativeRegisterBoundary(*call);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(call);
      llvm::Value *read = createRegisterRead(builder, *info, units);
      if (read == nullptr) {
        continue;
      }
      call->replaceAllUsesWith(read);
      call->eraseFromParent();
      ++summary.Entries;
    }
  }

  // 删掉不再使用的边界声明。
  std::vector<llvm::Function *> dead;
  for (llvm::Function &function : module) {
    if (function.isDeclaration() && function.use_empty() &&
        isNativeRegisterBoundaryName(function.getName())) {
      dead.push_back(&function);
    }
  }
  for (llvm::Function *function : dead) {
    function->eraseFromParent();
    ++summary.RemovedDeclarations;
  }
  return summary;
}

void printNativeRegisterBoundaryMaterializeSummary(
    const NativeRegisterBoundaryMaterializeSummary &summary,
    llvm::raw_ostream &os) {
  os << "Native register boundary materialize: entries=" << summary.Entries
     << " call_ins=" << summary.CallIns
     << " call_outs=" << summary.CallOuts << " exits=" << summary.Exits
     << " entry_pre_stores_skipped=" << summary.EntryPreStoresSkipped
     << " removed_declarations=" << summary.RemovedDeclarations << "\n";
}

} // namespace notdec::bin2llvm
