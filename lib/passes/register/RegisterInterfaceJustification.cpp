#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceJustification.h"

#include "RegisterEliminationInternal.h"
#include "core/NotDecIntrinsics.h"
#include "passes/register/RegisterModel.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace {

bool hasExternalAbiConvention(const llvm::Function &function) {
  llvm::MDNode *metadata = function.getMetadata("notdec.abi");
  if (metadata == nullptr) {
    return false;
  }
  for (const llvm::MDOperand &operand : metadata->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text != nullptr && text->getString() == "conventions=external") {
      return true;
    }
  }
  return false;
}

bool isRegisterGlobalPointer(const llvm::Value *value) {
  if (value == nullptr || !value->getType()->isPointerTy()) {
    return false;
  }
  const llvm::Value *underlying = llvm::getUnderlyingObject(value);
  auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
      const_cast<llvm::Value *>(underlying));
  return global != nullptr && global->getMetadata("notdec.register") != nullptr;
}

bool isBareRegisterRead(const llvm::Instruction &instruction) {
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    return isRegisterGlobalPointer(load->getPointerOperand());
  }
  auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
  if (call == nullptr || call->arg_size() == 0) {
    return false;
  }
  llvm::Function *callee = call->getCalledFunction();
  if (callee == nullptr ||
      !callee->getName().starts_with("notdec.partial_read.")) {
    return false;
  }
  return isRegisterGlobalPointer(call->getArgOperand(0));
}

bool isBareRegisterReadValue(const llvm::Value *value) {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(value);
  return instruction != nullptr && isBareRegisterRead(*instruction);
}

unsigned returnFieldCount(const llvm::Function &function) {
  llvm::Type *type = function.getReturnType();
  if (type->isVoidTy()) {
    return 0;
  }
  if (auto *structType = llvm::dyn_cast<llvm::StructType>(type)) {
    return structType->getNumElements();
  }
  return 1;
}

const llvm::AllocaInst *localAllocaOf(const llvm::Value *pointer,
                                      const llvm::Function &function) {
  if (pointer == nullptr || !pointer->getType()->isPointerTy()) {
    return nullptr;
  }
  const llvm::Value *underlying = llvm::getUnderlyingObject(pointer);
  const auto *alloca =
      llvm::dyn_cast_or_null<llvm::AllocaInst>(underlying);
  if (alloca == nullptr || alloca->getFunction() != &function) {
    return nullptr;
  }
  return alloca;
}

// 本地 alloca 是否逃逸。逃逸的 alloca 的 store 是 sink；不逃逸的只当函数内
// 数据流处理（store 通过后续 useful load 反向标记）。
bool allocaEscapes(const llvm::AllocaInst &alloca) {
  llvm::SmallVector<const llvm::Value *, 8> worklist{&alloca};
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (const llvm::User *user : value->users()) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() == value) {
          continue;
        }
        return true;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand() == value) {
          continue;
        }
        return true;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        worklist.push_back(gep);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        worklist.push_back(cast);
        continue;
      }
      if (auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user)) {
        if (intrinsic->isLifetimeStartOrEnd()) {
          continue;
        }
        return true;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            callee->getName().starts_with(
                "notdec.register.native_frame.keep")) {
          continue;
        }
        return true;
      }
      return true;
    }
  }
  return false;
}

bool storeIsObservableSink(const llvm::StoreInst &store) {
  const llvm::Value *pointer = store.getPointerOperand();
  if (isRegisterGlobalPointer(pointer)) {
    return false;
  }
  const llvm::AllocaInst *alloca =
      localAllocaOf(pointer, *store.getFunction());
  if (alloca != nullptr && !allocaEscapes(*alloca)) {
    return false;
  }
  return true;
}

bool isExternalCall(const llvm::CallBase &call,
                    const std::map<llvm::Function *, bool> &external) {
  if (isNotDecRegisterHelperCall(call)) {
    return false;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return true;
  }
  if (callee->isIntrinsic()) {
    return false;
  }
  if (callee->isDeclaration()) {
    return true;
  }
  auto it = external.find(callee);
  return it != external.end() && it->second;
}

bool isNotDecValueHelper(llvm::StringRef name) {
  return name.starts_with("notdec.unknown") ||
         name.starts_with("notdec.register.summary_clobber") ||
         name.starts_with("notdec.vararg_unknown");
}

} // namespace

bool isNativeRegisterInterfaceExternallyVisible(
    const llvm::Function &function) {
  if (function.isDeclaration()) {
    return true;
  }
  return !function.hasLocalLinkage() || function.hasAddressTaken() ||
         hasExternalAbiConvention(function);
}

namespace {

class Justifier {
public:
  Justifier(llvm::Module &module,
            const NativeRegisterInterfaceJustificationOptions &options)
      : Module(module), Options(options) {
    build();
  }

  NativeInterfaceJustification run();

private:
  void build();
  void seedSinks();
  void drainWorklist();
  void processValue(llvm::Value *value);
  void processInstruction(llvm::Instruction &instruction);
  void processCallResult(llvm::CallBase &call);
  void markValue(llvm::Value *value);
  void markParam(llvm::Function *function, unsigned index);
  void markReturn(llvm::Function *function, unsigned index);
  void markReturnField(llvm::Value *value, unsigned index);
  void markAllInsertedValues(llvm::Value *value);
  void markAggregateStores(llvm::AllocaInst &alloca);
  void computeFedState();
  bool isExternal(const llvm::Function &function) const;

  llvm::Module &Module;
  const NativeRegisterInterfaceJustificationOptions &Options;
  std::map<llvm::Function *, bool> External;
  std::map<llvm::Function *, unsigned> ReturnFields;
  std::map<llvm::Function *, std::vector<llvm::CallBase *>> CallSites;
  std::map<llvm::Function *, std::set<unsigned>> UsefulParams;
  std::map<llvm::Function *, std::set<unsigned>> UsefulReturns;
  std::map<llvm::Function *, std::set<unsigned>> FedParams;
  llvm::DenseSet<llvm::Value *> UsefulValues;
  std::deque<llvm::Value *> Worklist;
};

void Justifier::build() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    bool external = isNativeRegisterInterfaceExternallyVisible(function);
    if (!external && Options.PinnedFunctions != nullptr &&
        Options.PinnedFunctions->count(function.getName().str()) != 0) {
      external = true;
    }
    External[&function] = external;
    ReturnFields[&function] = returnFieldCount(function);
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr && !callee->isDeclaration() &&
            External.count(callee) != 0) {
          CallSites[callee].push_back(call);
        }
      }
    }
  }
}

bool Justifier::isExternal(const llvm::Function &function) const {
  auto it = External.find(const_cast<llvm::Function *>(&function));
  return it != External.end() && it->second;
}

void Justifier::markValue(llvm::Value *value) {
  if (value == nullptr || llvm::isa<llvm::Constant>(value) ||
      llvm::isa<llvm::GlobalValue>(value) ||
      llvm::isa<llvm::BasicBlock>(value) ||
      llvm::isa<llvm::MetadataAsValue>(value)) {
    return;
  }
  if (!UsefulValues.insert(value).second) {
    return;
  }
  Worklist.push_back(value);
}

void Justifier::markParam(llvm::Function *function, unsigned index) {
  if (function == nullptr || function->isDeclaration() ||
      index >= function->arg_size()) {
    return;
  }
  if (!UsefulParams[function].insert(index).second) {
    return;
  }
  markValue(function->getArg(index));
  auto it = CallSites.find(function);
  if (it == CallSites.end()) {
    return;
  }
  for (llvm::CallBase *call : it->second) {
    if (index < call->arg_size()) {
      markValue(call->getArgOperand(index));
    }
  }
}

void Justifier::markReturn(llvm::Function *function, unsigned index) {
  if (function == nullptr || function->isDeclaration() ||
      index >= returnFieldCount(*function)) {
    return;
  }
  if (!UsefulReturns[function].insert(index).second) {
    return;
  }
  for (llvm::BasicBlock &block : *function) {
    auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
    if (ret == nullptr || ret->getReturnValue() == nullptr) {
      continue;
    }
    markReturnField(ret->getReturnValue(), index);
  }
}

void Justifier::markReturnField(llvm::Value *value, unsigned index) {
  llvm::SmallVector<llvm::Value *, 8> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (llvm::isa<llvm::UndefValue>(current) ||
        llvm::isa<llvm::Constant>(current)) {
      continue;
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(current)) {
      llvm::ArrayRef<unsigned> indices = insert->getIndices();
      if (!indices.empty() && indices.front() == index) {
        markValue(insert->getInsertedValueOperand());
      } else {
        worklist.push_back(insert->getAggregateOperand());
      }
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(current)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        worklist.push_back(incoming);
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(current)) {
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(current)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !isNotDecRegisterHelperCall(*call)) {
        markReturn(callee, index);
      } else {
        markValue(current);
      }
      continue;
    }
    markValue(current);
  }
}

void Justifier::markAllInsertedValues(llvm::Value *value) {
  llvm::SmallVector<llvm::Value *, 8> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(current)) {
      markValue(insert->getInsertedValueOperand());
      worklist.push_back(insert->getAggregateOperand());
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(current)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        worklist.push_back(incoming);
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(current)) {
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(current)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !isNotDecRegisterHelperCall(*call)) {
        for (unsigned index = 0; index < returnFieldCount(*callee); ++index) {
          markReturn(callee, index);
        }
      }
      continue;
    }
  }
}

void Justifier::markAggregateStores(llvm::AllocaInst &alloca) {
  // 通过派生指针（GEP/bitcast）找 store：只看 alloca 的直接 user 会漏掉
  // `store ..., gep alloca, i`，从而把喂给本地栈槽的参数误判成 dead。
  llvm::SmallVector<const llvm::Value *, 8> worklist{&alloca};
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (const llvm::User *user : value->users()) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (llvm::getUnderlyingObject(store->getPointerOperand()) == &alloca) {
          markValue(const_cast<llvm::Value *>(store->getValueOperand()));
          markValue(const_cast<llvm::Value *>(store->getPointerOperand()));
        }
        continue;
      }
      if (llvm::isa<llvm::GetElementPtrInst>(user) ||
          llvm::isa<llvm::BitCastInst>(user)) {
        worklist.push_back(user);
      }
    }
  }
}

void Justifier::processValue(llvm::Value *value) {
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
    markParam(argument->getParent(), argument->getArgNo());
    return;
  }
  if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value)) {
    processInstruction(*instruction);
  }
}

void Justifier::processCallResult(llvm::CallBase &call) {
  if (call.getType()->isVoidTy()) {
    return;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (callee != nullptr && isNotDecRegisterHelperCall(call)) {
    llvm::StringRef name = callee->getName();
    if (name.starts_with("notdec.partial_read.") ||
        isNotDecValueHelper(name)) {
      return;
    }
    for (unsigned index = 0; index < call.arg_size(); ++index) {
      markValue(call.getArgOperand(index));
    }
    return;
  }
  if (callee == nullptr || callee->isDeclaration() || isExternal(*callee)) {
    for (unsigned index = 0; index < call.arg_size(); ++index) {
      markValue(call.getArgOperand(index));
    }
    return;
  }
  // 内部 callee 的整个返回值被使用：所有返回字段都有用。
  for (unsigned index = 0; index < returnFieldCount(*callee); ++index) {
    markReturn(callee, index);
  }
}

void Justifier::processInstruction(llvm::Instruction &instruction) {
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    markValue(load->getPointerOperand());
    const llvm::Value *underlying =
        llvm::getUnderlyingObject(load->getPointerOperand());
    if (auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(
            const_cast<llvm::Value *>(underlying))) {
      if (alloca->getFunction() == load->getFunction()) {
        markAggregateStores(*alloca);
      }
    }
    return;
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
    markValue(store->getValueOperand());
    markValue(store->getPointerOperand());
    return;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&instruction)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      markValue(incoming);
    }
    return;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(&instruction)) {
    markValue(select->getCondition());
    markValue(select->getTrueValue());
    markValue(select->getFalseValue());
    return;
  }
  if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(&instruction)) {
    llvm::Value *aggregate = extract->getAggregateOperand();
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(aggregate)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !isNotDecRegisterHelperCall(*call) && !isExternal(*callee)) {
        if (extract->getNumIndices() == 1) {
          markReturn(callee, extract->getIndices().front());
        } else {
          for (unsigned index = 0; index < returnFieldCount(*callee);
               ++index) {
            markReturn(callee, index);
          }
        }
        return;
      }
    }
    markValue(aggregate);
    return;
  }
  if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(&instruction)) {
    bool isContainer = true;
    for (llvm::User *user : insert->users()) {
      if (!llvm::isa<llvm::InsertValueInst>(user) &&
          !llvm::isa<llvm::ReturnInst>(user)) {
        isContainer = false;
        break;
      }
    }
    if (isContainer) {
      return;
    }
    markAllInsertedValues(insert);
    return;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&instruction)) {
    markValue(gep->getPointerOperand());
    for (llvm::Value *index : gep->indices()) {
      markValue(index);
    }
    return;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    processCallResult(*call);
    return;
  }
  if (llvm::isa<llvm::AllocaInst>(&instruction)) {
    return;
  }
  for (llvm::Value *operand : instruction.operands()) {
    markValue(operand);
  }
}

void Justifier::seedSinks() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration() || !isExternal(function)) {
      continue;
    }
    for (unsigned index = 0; index < returnFieldCount(function); ++index) {
      markReturn(&function, index);
    }
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
          if (storeIsObservableSink(*store)) {
            markValue(store->getValueOperand());
            markValue(store->getPointerOperand());
          }
          continue;
        }
        if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&instruction)) {
          if (branch->isConditional()) {
            markValue(branch->getCondition());
          }
          continue;
        }
        if (auto *switchInst =
                llvm::dyn_cast<llvm::SwitchInst>(&instruction)) {
          markValue(switchInst->getCondition());
          continue;
        }
        if (auto *resume = llvm::dyn_cast<llvm::ResumeInst>(&instruction)) {
          markValue(resume->getValue());
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
          if (isExternalCall(*call, External)) {
            for (unsigned index = 0; index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
            if (call->isIndirectCall()) {
              markValue(call->getCalledOperand());
            }
            continue;
          }
          auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call);
          if (intrinsic != nullptr && intrinsic->mayWriteToMemory()) {
            for (unsigned index = 0; index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
          }
        }
      }
    }
  }
}

void Justifier::drainWorklist() {
  while (!Worklist.empty()) {
    llvm::Value *value = Worklist.front();
    Worklist.pop_front();
    processValue(value);
  }
}

bool operandMayReal(llvm::Value *value,
                    const llvm::DenseMap<llvm::Value *, bool> &mayReal,
                    const std::map<llvm::Function *, std::set<unsigned>>
                        &fed) {
  if (value == nullptr) {
    return false;
  }
  if (llvm::isa<llvm::UndefValue>(value) ||
      llvm::isa<llvm::PoisonValue>(value)) {
    return false;
  }
  if (llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::GlobalValue>(value)) {
    return true;
  }
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
    auto it = fed.find(argument->getParent());
    return it != fed.end() &&
           it->second.count(argument->getArgNo()) != 0;
  }
  if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value)) {
    return mayReal.lookup(instruction);
  }
  return false;
}

bool computeMayRealInstruction(
    llvm::Instruction &instruction,
    const llvm::DenseMap<llvm::Value *, bool> &mayReal,
    const std::map<llvm::Function *, std::set<unsigned>> &fed) {
  if (instruction.getType()->isVoidTy()) {
    return false;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    return !isRegisterGlobalPointer(load->getPointerOperand());
  }
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
    (void)alloca;
    return true;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr && isNotDecRegisterHelperCall(*call)) {
      llvm::StringRef name = callee->getName();
      if (name.starts_with("notdec.partial_read.") ||
          isNotDecValueHelper(name)) {
        return false;
      }
      for (unsigned index = 0; index < call->arg_size(); ++index) {
        if (operandMayReal(call->getArgOperand(index), mayReal, fed)) {
          return true;
        }
      }
      return false;
    }
    // 外部/内部调用结果一律按真实来源处理（保守；M1 可细化内部返回）。
    return true;
  }
  for (llvm::Value *operand : instruction.operands()) {
    if (operandMayReal(operand, mayReal, fed)) {
      return true;
    }
  }
  return false;
}

void Justifier::computeFedState() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    std::set<unsigned> &fed = FedParams[&function];
    if (isExternal(function)) {
      for (unsigned index = 0; index < function.arg_size(); ++index) {
        fed.insert(index);
      }
    }
    if (!fed.empty()) {
      continue;
    }
  }
  const unsigned maxRounds = 8;
  for (unsigned round = 0; round < maxRounds; ++round) {
    bool changed = false;
    llvm::DenseMap<llvm::Value *, bool> mayReal;
    for (unsigned pass = 0; pass < 4; ++pass) {
      for (llvm::Function &function : Module) {
        if (function.isDeclaration()) {
          continue;
        }
        for (llvm::Instruction &instruction : llvm::instructions(function)) {
          if (!instruction.getType()->isVoidTy()) {
            bool value = computeMayRealInstruction(instruction, mayReal,
                                                   FedParams);
            if (value && !mayReal.lookup(&instruction)) {
              mayReal[&instruction] = true;
            }
          }
        }
      }
    }
    for (auto &[callee, calls] : CallSites) {
      if (callee->isDeclaration() || isExternal(*callee)) {
        continue;
      }
      std::set<unsigned> &fed = FedParams[callee];
      for (llvm::CallBase *call : calls) {
        for (unsigned index = 0; index < call->arg_size(); ++index) {
          if (fed.count(index) != 0) {
            continue;
          }
          if (operandMayReal(call->getArgOperand(index), mayReal, FedParams)) {
            fed.insert(index);
            changed = true;
          }
        }
      }
    }
    if (!changed) {
      break;
    }
  }
}

NativeInterfaceJustification Justifier::run() {
  NativeInterfaceJustification result;
  seedSinks();
  drainWorklist();
  computeFedState();

  uint64_t usefulInstructionValues = 0;
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++result.Summary.Functions;
    result.Summary.Params += function.arg_size();
    result.Summary.ReturnFields += returnFieldCount(function);
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (!instruction.getType()->isVoidTy()) {
        ++result.Summary.Values;
      }
      if (UsefulValues.count(&instruction) != 0) {
        ++usefulInstructionValues;
      }
      if (isBareRegisterRead(instruction)) {
        ++result.Summary.BareReads;
        const bool useful = UsefulValues.count(&instruction) != 0;
        if (useful) {
          ++result.Summary.UsefulBareReads;
        } else {
          ++result.Summary.DeadBareReads;
        }
        std::vector<std::string> &examples =
            useful ? result.UsefulBareReadExamples
                   : result.DeadBareReadExamples;
        if (examples.size() < 5) {
          std::string text;
          llvm::raw_string_ostream stream(text);
          instruction.print(stream);
          stream.flush();
          examples.push_back(function.getName().str() + ": " + text);
        }
      }
    }
  }
  result.Summary.UsefulValues = usefulInstructionValues;

  std::vector<std::tuple<uint64_t, std::string, uint64_t, uint64_t, uint64_t>>
      examples;
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    const std::string name = function.getName().str();
    const bool pinned =
        isExternal(function) || hasExternalAbiConvention(function) ||
        (Options.PinnedFunctions != nullptr &&
         Options.PinnedFunctions->count(name) != 0);
    std::vector<unsigned> droppedParams;
    std::vector<unsigned> droppedReturns;
    if (!pinned) {
      auto paramsIt = UsefulParams.find(&function);
      auto fedIt = FedParams.find(&function);
      const bool varArg = function.isVarArg();
      for (unsigned index = 0; index < function.arg_size(); ++index) {
        const bool useful = paramsIt != UsefulParams.end() &&
                            paramsIt->second.count(index) != 0;
        const bool fed = fedIt != FedParams.end() &&
                         fedIt->second.count(index) != 0;
        if (!useful || !fed) {
          if (varArg) {
            // 变参固定参数先保守保留；后续 M1 再细化。
            continue;
          }
          if (!useful) {
            ++result.Summary.DroppedParamsUnused;
            if (function.getArg(index)->use_empty()) {
              ++result.Summary.DroppedParamsNoUses;
            }
          } else {
            ++result.Summary.DroppedParamsUnfed;
          }
          // 成本模型：裁掉形参要在 callee entry 补一条裸读（added=1，除非
          // 形参完全没人用），只有至少一个调用点的实参是"只被这次调用使用
          // 的裸读"（removed>0）才值得。否则会出现"删 0 条、加 1 条"的净亏。
          // !useful 形参用零值替换，不新增裸读；useful 形参才需要在 callee
          // entry 补一条同寄存器裸读。
          const bool added =
              useful && !function.getArg(index)->use_empty();
          uint64_t removed = 0;
          auto callIt = CallSites.find(&function);
          if (callIt != CallSites.end()) {
            for (llvm::CallBase *call : callIt->second) {
              if (index >= call->arg_size()) {
                continue;
              }
              llvm::Value *arg = call->getArgOperand(index);
              if (arg != nullptr && arg->hasOneUse() &&
                  isBareRegisterReadValue(arg)) {
                ++removed;
              }
            }
          }
          if (!useful || removed > (added ? 1u : 0u)) {
            droppedParams.push_back(index);
            if (!useful) {
              result.UnusedParams[name].push_back(index);
            }
            ++result.Summary.DroppedParamsBeneficial;
          } else {
            ++result.Summary.DroppedParamsCostRejected;
          }
        }
      }
      auto returnsIt = UsefulReturns.find(&function);
      for (unsigned index = 0; index < returnFieldCount(function); ++index) {
        const bool useful = returnsIt != UsefulReturns.end() &&
                            returnsIt->second.count(index) != 0;
        if (!useful) {
          droppedReturns.push_back(index);
        }
      }
    }
    result.Summary.UsefulParams +=
        UsefulParams.count(&function) == 0
            ? 0
            : static_cast<uint64_t>(UsefulParams[&function].size());
    result.Summary.FedParams +=
        FedParams.count(&function) == 0
            ? 0
            : static_cast<uint64_t>(FedParams[&function].size());
    result.Summary.UsefulReturnFields +=
        UsefulReturns.count(&function) == 0
            ? 0
            : static_cast<uint64_t>(UsefulReturns[&function].size());
    result.Summary.DroppedParams += droppedParams.size();
    result.Summary.DroppedReturnFields += droppedReturns.size();
    if (!droppedParams.empty()) {
      result.DroppedParams[name] = std::move(droppedParams);
    }
    if (!droppedReturns.empty()) {
      result.DroppedReturns[name] = std::move(droppedReturns);
    }
    const uint64_t weight =
        (result.DroppedParams.count(name) == 0
             ? 0
             : result.DroppedParams[name].size()) +
        (result.DroppedReturns.count(name) == 0
             ? 0
             : result.DroppedReturns[name].size());
    if (weight != 0) {
      examples.emplace_back(weight, name,
                            result.DroppedParams.count(name) == 0
                                ? 0
                                : result.DroppedParams[name].size(),
                            result.DroppedReturns.count(name) == 0
                                ? 0
                                : result.DroppedReturns[name].size(),
                            function.arg_size());
    }
  }
  std::sort(examples.begin(), examples.end(),
            [](const auto &lhs, const auto &rhs) {
              if (std::get<0>(lhs) != std::get<0>(rhs)) {
                return std::get<0>(lhs) > std::get<0>(rhs);
              }
              return std::get<1>(lhs) < std::get<1>(rhs);
            });
  const size_t exampleLimit = std::min<size_t>(examples.size(), 8);
  for (size_t index = 0; index < exampleLimit; ++index) {
    const auto &[weight, name, droppedParams, droppedReturns, params] =
        examples[index];
    (void)weight;
    result.Examples.push_back(
        name + "(params=" + std::to_string(params) +
        ",dropped_params=" + std::to_string(droppedParams) +
        ",dropped_returns=" + std::to_string(droppedReturns) + ")");
  }
  if (const char *trace = ::getenv("NOTDEC_JUSTIFY_TRACE")) {
    llvm::SmallVector<llvm::StringRef, 8> names;
    llvm::StringRef(trace).split(names, ',');
    for (llvm::StringRef name : names) {
      if (name.empty()) {
        continue;
      }
      auto functionIt = std::find_if(
          Module.begin(), Module.end(), [&](const llvm::Function &function) {
            return function.getName() == name;
          });
      if (functionIt == Module.end()) {
        result.Examples.push_back("trace " + name.str() + ": <missing>");
        continue;
      }
      llvm::Function &function = *functionIt;
      std::string info = "trace " + name.str() +
                         " external=" +
                         (isExternal(function) ? "true" : "false") +
                         " return_fields=" +
                         std::to_string(returnFieldCount(function)) +
                         " useful_returns=" +
                         std::to_string(UsefulReturns[&function].size()) +
                         " dropped_returns=" +
                         std::to_string(result.DroppedReturns.count(
                                            name.str())
                                            ? result.DroppedReturns[name.str()]
                                                  .size()
                                            : 0) +
                         " params=" + std::to_string(function.arg_size()) +
                         " useful_params=" +
                         std::to_string(UsefulParams[&function].size()) +
                         " fed_params=" +
                         std::to_string(FedParams[&function].size()) +
                         " dropped_params=" +
                         std::to_string(result.DroppedParams.count(name.str())
                                            ? result.DroppedParams[name.str()]
                                                  .size()
                                            : 0);
      result.Examples.push_back(std::move(info));
    }
  }
  return result;
}

} // namespace

NativeInterfaceJustification justifyNativeRegisterInterface(
    llvm::Module &module,
    const NativeRegisterInterfaceJustificationOptions &options) {
  Justifier justifier(module, options);
  return justifier.run();
}

namespace {

llvm::Value *createDroppedParamRead(llvm::IRBuilder<> &builder,
                                    llvm::Module &module,
                                    const NativeSignatureSlot &slot,
                                    llvm::Type *argType) {
  const RegisterUnit *unit = slot.Unit;
  if (unit == nullptr || unit->Global == nullptr) {
    return nullptr;
  }
  llvm::GlobalVariable *global = unit->Global;
  auto *storageType =
      llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
  if (storageType == nullptr) {
    return nullptr;
  }
  const unsigned fullWidth = storageType->getBitWidth();
  const unsigned width = slot.SizeBits == 0 ? fullWidth : slot.SizeBits;
  const unsigned offset = slot.OffsetBits;
  if (width == 0 || offset + width > fullWidth) {
    return nullptr;
  }
  llvm::LLVMContext &context = module.getContext();
  llvm::Value *read = nullptr;
  if (width == fullWidth && offset == 0) {
    auto *load =
        builder.CreateLoad(global->getValueType(), global,
                           unit->Name + ".dropped_arg");
    load->setAlignment(llvm::Align(4));
    read = load;
  } else {
    llvm::Type *resultType = llvm::IntegerType::get(context, width);
    llvm::Function *helper = getOrInsertNativeRegisterPartialRead(
        module, global->getType(), resultType, fullWidth, width);
    read = builder.CreateCall(
        helper,
        {global, llvm::ConstantInt::get(
                     llvm::Type::getInt64Ty(context), offset)},
        unit->Name + ".dropped_arg");
  }
  if (argType != nullptr && read->getType() != argType) {
    if (!read->getType()->isIntegerTy() || !argType->isIntegerTy()) {
      return nullptr;
    }
    read = builder.CreateZExtOrTrunc(read, argType,
                                     unit->Name + ".dropped_arg.cast");
  }
  if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(read)) {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "reason=param_not_fed"),
        llvm::MDString::get(context, "name=" + unit->Name)};
    instruction->setMetadata("notdec.register.summary_ssa.dropped_arg",
                             llvm::MDNode::get(context, fields));
  }
  return read;
}

uint64_t clearReturnFieldBinding(llvm::Value *aggregate, unsigned index,
                                 llvm::Constant *zero) {
  uint64_t patched = 0;
  llvm::SmallVector<llvm::Value *, 8> worklist{aggregate};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(current)) {
      llvm::ArrayRef<unsigned> indices = insert->getIndices();
      if (!indices.empty() && indices.front() == index) {
        // 幂等：第二轮分析会再次列出已经清过的字段，不能重复计数，
        // 否则迭代永远不会收敛。
        if (insert->getOperand(
                llvm::InsertValueInst::getInsertedValueOperandIndex()) !=
            zero) {
          insert->setOperand(
              llvm::InsertValueInst::getInsertedValueOperandIndex(), zero);
          ++patched;
        }
      } else {
        worklist.push_back(insert->getAggregateOperand());
      }
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(current)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        worklist.push_back(incoming);
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(current)) {
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }
    // 直接转发 callee 调用结果：由 callee 自己的返回绑定处理。
  }
  return patched;
}

} // namespace

NativeInterfaceJustificationApplySummary
applyNativeRegisterInterfaceJustification(
    llvm::Module &module, const NativeInterfaceJustification &result) {
  NativeInterfaceJustificationApplySummary summary;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto it = result.DroppedReturns.find(function.getName().str());
    if (it == result.DroppedReturns.end()) {
      continue;
    }
    llvm::Type *returnType = function.getReturnType();
    if (returnType->isVoidTy()) {
      continue;
    }
    const bool structReturn = llvm::isa<llvm::StructType>(returnType);
    for (unsigned index : it->second) {
      if (index >= returnFieldCount(function)) {
        continue;
      }
      llvm::Constant *zero = nullptr;
      if (structReturn) {
        auto *structType = llvm::cast<llvm::StructType>(returnType);
        zero = llvm::Constant::getNullValue(structType->getElementType(index));
      } else {
        zero = llvm::Constant::getNullValue(returnType);
      }
      for (llvm::BasicBlock &block : function) {
        auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
        if (ret == nullptr || ret->getReturnValue() == nullptr) {
          continue;
        }
        if (!structReturn) {
          if (index == 0 && ret->getReturnValue() != zero) {
            ret->setOperand(0, zero);
            ++summary.ReturnFieldsCleared;
          }
          continue;
        }
        summary.ReturnFieldsCleared +=
            clearReturnFieldBinding(ret->getReturnValue(), index, zero);
      }
    }
  }
  return summary;
}

NativeInterfaceApplyResult applyNativeRegisterInterfaceJustification(
    llvm::Module &module, const NativeInterfaceJustification &result,
    const SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    bool applyParams) {
  (void)units;
  NativeInterfaceApplyResult summary;
  NativeInterfaceJustificationApplySummary returnSummary =
      applyNativeRegisterInterfaceJustification(module, result);
  summary.ReturnFieldsCleared = returnSummary.ReturnFieldsCleared;
  if (!applyParams) {
    return summary;
  }
  // 先把 shape 按名字快照下来：apply 过程中会 erase 旧函数，state.Shapes
  // 里对应 key 会悬空；按名字查避免再次解引用。
  std::map<std::string, const SignatureShape *> shapesByName;
  for (const auto &[candidate, shape] : state.Shapes) {
    if (candidate != nullptr) {
      shapesByName[candidate->getName().str()] = &shape;
    }
  }
  std::vector<llvm::Function *> functions;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      functions.push_back(&function);
    }
  }
  for (llvm::Function *function : functions) {
    if (function->isDeclaration()) {
      continue;
    }
    auto dropIt = result.DroppedParams.find(function->getName().str());
    if (dropIt == result.DroppedParams.end()) {
      continue;
    }
    if (function->hasAddressTaken() || function->isVarArg()) {
      continue;
    }
    auto shapeIt = shapesByName.find(function->getName().str());
    const SignatureShape *shape =
        shapeIt == shapesByName.end() ? nullptr : shapeIt->second;
    if (shape == nullptr || shape->Params.size() != function->arg_size()) {
      continue;
    }
    bool onlyDirectCalls = true;
    for (llvm::User *user : function->users()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call == nullptr || call->getCalledFunction() != function ||
          llvm::isa<llvm::CallBrInst>(call)) {
        onlyDirectCalls = false;
        break;
      }
    }
    if (!onlyDirectCalls) {
      continue;
    }
    llvm::SmallVector<unsigned, 8> drops;
    for (unsigned index : dropIt->second) {
      if (index >= function->arg_size()) {
        continue;
      }
      const NativeSignatureSlot &slot = shape->Params[index];
      if (slot.Kind != NativeSignatureSlotKind::IntegerRegister ||
          slot.Unit == nullptr || slot.Unit->Global == nullptr) {
        continue;
      }
      if (!function->getArg(index)->getType()->isIntegerTy()) {
        continue;
      }
      auto *storageType = llvm::dyn_cast<llvm::IntegerType>(
          slot.Unit->Global->getValueType());
      if (storageType == nullptr) {
        continue;
      }
      const unsigned fullWidth = storageType->getBitWidth();
      const unsigned width = slot.SizeBits == 0 ? fullWidth : slot.SizeBits;
      if (width == 0 || slot.OffsetBits + width > fullWidth) {
        continue;
      }
      drops.push_back(index);
    }
    if (drops.empty()) {
      continue;
    }
    llvm::SmallVector<bool, 8> dropped(function->arg_size(), false);
    for (unsigned index : drops) {
      dropped[index] = true;
    }
    llvm::SmallVector<llvm::Type *, 8> newParams;
    llvm::SmallVector<unsigned, 8> oldToNew(function->arg_size(), ~0u);
    for (unsigned index = 0; index < function->arg_size(); ++index) {
      if (dropped[index]) {
        continue;
      }
      oldToNew[index] = newParams.size();
      newParams.push_back(function->getArg(index)->getType());
    }
    llvm::FunctionType *newType = llvm::FunctionType::get(
        function->getReturnType(), newParams, function->isVarArg());
    // 注意：带 Module* 的 Function::Create 会自己插入模块；这里必须先创建
    // 未插入的函数，再在 old function 前手动 insert（和 createReplacementFunction
    // 一致），否则二次插入会破坏 FunctionList 的 intrusive list。
    llvm::Function *newFunction = llvm::Function::Create(
        newType, function->getLinkage(), function->getAddressSpace());
    llvm::AttributeList oldAttrs = function->getAttributes();
    llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
    for (unsigned index = 0; index < function->arg_size(); ++index) {
      if (!dropped[index]) {
        paramAttrs.push_back(oldAttrs.getParamAttrs(index));
      }
    }
    newFunction->setAttributes(llvm::AttributeList::get(
        module.getContext(), oldAttrs.getFnAttrs(), oldAttrs.getRetAttrs(),
        paramAttrs));
    newFunction->copyMetadata(function, 0);
    newFunction->setCallingConv(function->getCallingConv());
    newFunction->setComdat(function->getComdat());
    newFunction->setSection(function->getSection());
    newFunction->setAlignment(function->getAlign());
    // 没有 personality 时不要调用 getPersonalityFn()（LLVM 22 里对无
    // personality 的函数取值会读无效的 hung-off operand 列表，hexx64 上
    // 直接 segfault）。
    if (function->hasPersonalityFn()) {
      newFunction->setPersonalityFn(function->getPersonalityFn());
    }
    newFunction->setVisibility(function->getVisibility());
    newFunction->setDLLStorageClass(function->getDLLStorageClass());
    newFunction->setUnnamedAddr(function->getUnnamedAddr());
    if (function->hasGC()) {
      newFunction->setGC(function->getGC());
    }
    newFunction->setDSOLocal(function->isDSOLocal());
    module.getFunctionList().insert(function->getIterator(), newFunction);
    newFunction->takeName(function);
    newFunction->splice(newFunction->begin(), function);
    for (unsigned index = 0; index < function->arg_size(); ++index) {
      if (dropped[index]) {
        continue;
      }
      function->getArg(index)->replaceAllUsesWith(
          newFunction->getArg(oldToNew[index]));
    }
    llvm::BasicBlock &entry = newFunction->getEntryBlock();
    llvm::IRBuilder<> builder(&*entry.getFirstInsertionPt());
    auto unusedIt = result.UnusedParams.find(function->getName().str());
    std::set<unsigned> unusedParams;
    if (unusedIt != result.UnusedParams.end()) {
      unusedParams.insert(unusedIt->second.begin(), unusedIt->second.end());
    }
    for (unsigned index : drops) {
      if (function->getArg(index)->use_empty()) {
        // 完全没人用：不需要补裸读。
        continue;
      }
      llvm::Value *replacement = nullptr;
      if (unusedParams.count(index) != 0) {
        // 分析证明 callee 内没有任何 sink 路径用到它：和返回字段裁剪一样，
        // 用类型零值替换，避免新增裸读；死链由 DCE 清掉。
        replacement = llvm::Constant::getNullValue(
            function->getArg(index)->getType());
      } else {
        replacement = createDroppedParamRead(
            builder, module, shape->Params[index],
            function->getArg(index)->getType());
        if (replacement == nullptr) {
          replacement = unknownValueAt(
              builder, function->getArg(index)->getType(),
              shape->Params[index].Unit->Name + ".dropped_arg_unknown");
        }
      }
      function->getArg(index)->replaceAllUsesWith(replacement);
    }
    std::vector<llvm::CallBase *> calls;
    for (llvm::User *user : function->users()) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        calls.push_back(call);
      }
    }
    for (llvm::CallBase *oldCall : calls) {
      llvm::SmallVector<llvm::Value *, 8> args;
      for (unsigned index = 0; index < oldCall->arg_size(); ++index) {
        if (index < function->arg_size() && dropped[index]) {
          continue;
        }
        args.push_back(oldCall->getArgOperand(index));
      }
      llvm::IRBuilder<> callBuilder(oldCall);
      llvm::CallBase *newCall = nullptr;
      if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(oldCall)) {
        newCall = callBuilder.CreateInvoke(
            newFunction, invoke->getNormalDest(), invoke->getUnwindDest(),
            args, "");
      } else {
        newCall = callBuilder.CreateCall(newFunction, args, "");
      }
      newCall->setCallingConv(oldCall->getCallingConv());
      if (auto *oldCallInst = llvm::dyn_cast<llvm::CallInst>(oldCall)) {
        if (auto *newCallInst = llvm::dyn_cast<llvm::CallInst>(newCall)) {
          newCallInst->setTailCallKind(oldCallInst->getTailCallKind());
        }
      }
      llvm::AttributeList callAttrs = oldCall->getAttributes();
      llvm::SmallVector<llvm::AttributeSet, 8> callParamAttrs;
      for (unsigned index = 0; index < oldCall->arg_size(); ++index) {
        if (index < function->arg_size() && dropped[index]) {
          continue;
        }
        callParamAttrs.push_back(callAttrs.getParamAttrs(index));
      }
      newCall->setAttributes(llvm::AttributeList::get(
          module.getContext(), callAttrs.getFnAttrs(),
          callAttrs.getRetAttrs(), callParamAttrs));
      newCall->copyMetadata(*oldCall);
      newCall->setDebugLoc(oldCall->getDebugLoc());
      if (!oldCall->getType()->isVoidTy()) {
        oldCall->replaceAllUsesWith(newCall);
      }
      oldCall->eraseFromParent();
    }
    function->eraseFromParent();
    summary.ParamsDropped += drops.size();
  }
  return summary;
}

void printNativeRegisterInterfaceJustification(
    const NativeInterfaceJustification &result, llvm::raw_ostream &os) {
  const NativeRegisterInterfaceJustificationSummary &summary = result.Summary;
  os << "Native register interface justification: functions="
     << summary.Functions << " params=" << summary.Params
     << " useful_params=" << summary.UsefulParams
     << " fed_params=" << summary.FedParams
     << " dropped_params=" << summary.DroppedParams
     << " dropped_params_unused=" << summary.DroppedParamsUnused
     << " dropped_params_unfed=" << summary.DroppedParamsUnfed
     << " dropped_params_no_uses=" << summary.DroppedParamsNoUses
     << " dropped_params_beneficial="
     << summary.DroppedParamsBeneficial
     << " dropped_params_cost_rejected="
     << summary.DroppedParamsCostRejected
     << " returns=" << summary.ReturnFields
     << " useful_returns=" << summary.UsefulReturnFields
     << " dropped_returns=" << summary.DroppedReturnFields
     << " values=" << summary.Values
     << " useful_values=" << summary.UsefulValues
     << " bare_reads=" << summary.BareReads
     << " useful_bare_reads=" << summary.UsefulBareReads
     << " dead_bare_reads=" << summary.DeadBareReads << '\n';
  if (!result.Examples.empty()) {
    os << "  examples:";
    for (const std::string &example : result.Examples) {
      os << ' ' << example;
    }
    os << '\n';
  }
  for (const std::string &example : result.UsefulBareReadExamples) {
    os << "  useful_bare: " << example << '\n';
  }
  for (const std::string &example : result.DeadBareReadExamples) {
    os << "  dead_bare: " << example << '\n';
  }
}

} // namespace notdec::bin2llvm
