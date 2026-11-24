#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"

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
#include "llvm/IR/IRBuilder.h"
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
        // keep 标记说明帧可能被回调/未知指针观察；保守当成逃逸 sink。
        if (callee != nullptr &&
            callee->getName().starts_with(
                "notdec.register.native_frame.keep")) {
          return true;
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

bool isInterfacePruningExternallyVisible(
    const llvm::Function &function) {
  if (function.isDeclaration()) {
    return true;
  }
  return !function.hasLocalLinkage() || function.hasAddressTaken() ||
         hasExternalAbiConvention(function);
}

namespace {

std::optional<uint64_t> mdUInt(llvm::MDNode *entry, unsigned index) {
  if (entry == nullptr || entry->getNumOperands() <= index) {
    return std::nullopt;
  }
  auto *constant =
      llvm::dyn_cast<llvm::ConstantAsMetadata>(entry->getOperand(index));
  if (constant == nullptr) {
    return std::nullopt;
  }
  auto *integer = llvm::dyn_cast<llvm::ConstantInt>(constant->getValue());
  if (integer == nullptr) {
    return std::nullopt;
  }
  return integer->getZExtValue();
}

class Justifier {
public:
  Justifier(llvm::Module &module,
            const NativeInterfacePruningOptions &options)
      : Module(module), Options(options) {
    build();
  }

  NativeInterfacePruningResult run();

private:
  void build();
  void initializeSinkSet();
  void drainWorklist();
  void processValue(llvm::Value *value);
  void processInstruction(llvm::Instruction &instruction);
  void processCallResult(llvm::CallBase &call);
  void markValue(llvm::Value *value);
  void markParam(llvm::Function *function, unsigned index);
  void markReturn(llvm::Function *function, unsigned index);
  void markReturnField(llvm::Value *value, unsigned index);
  // 顶层字段敏感：把 aggregate 的第 index 个顶层字段沿
  // insertvalue/phi/select/call 传播；不把整个 aggregate 标 useful。
  void markAggregateField(llvm::Value *value, unsigned index);
  void markAllInsertedValues(llvm::Value *value);
  void markAggregateStores(llvm::AllocaInst &alloca);
  void computeFedState();
  bool isExternal(const llvm::Function &function) const;

  llvm::Module &Module;
  const NativeInterfacePruningOptions &Options;
  std::map<llvm::Function *, bool> External;
  std::map<llvm::Function *, unsigned> ReturnFields;
  // 外部可见定义只有 ABI 输出槽可观察；发明字段不是外部 sink。
  std::set<std::string> AbiOutputs;
  std::map<llvm::Function *, std::set<unsigned>> FixedReturnSinks;
  std::map<llvm::Function *, std::vector<llvm::CallBase *>> CallSites;
  std::map<llvm::Function *, std::set<unsigned>> UsefulParams;
  std::map<llvm::Function *, std::set<unsigned>> UsefulReturns;
  std::map<llvm::Function *, std::set<unsigned>> FedParams;
  llvm::DenseSet<llvm::Value *> UsefulValues;
  std::deque<llvm::Value *> Worklist;
};

void Justifier::build() {
  RegisterUnitMap units = collectRegisterUnits(Module);
  AbiFacts abi = collectAbiFacts(Module, units);
  for (const AbiFacts::RegisterSlot &slot : abi.IntegerOutputsInOrder) {
    AbiOutputs.insert(slot.UnitName);
  }
  for (const AbiFacts::RegisterSlot &slot : abi.FloatOutputsInOrder) {
    AbiOutputs.insert(slot.UnitName);
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    bool external = isInterfacePruningExternallyVisible(function);
    const bool pinned =
        Options.PinnedFunctions != nullptr &&
        Options.PinnedFunctions->count(function.getName().str()) != 0;
    if (!external && pinned) {
      external = true;
    }
    External[&function] = external;
    ReturnFields[&function] = returnFieldCount(function);
    if (!pinned && function.hasAddressTaken()) {
      // 地址被取：间接 call 的 callee 解析不出来，字段无法传播，保守整块当
      // sink（initializeSinkSet 的 fallback 会 mark 所有字段）。
      continue;
    }
    if (!function.hasLocalLinkage() || hasExternalAbiConvention(function) ||
        pinned) {
      std::set<unsigned> sinks;
      llvm::MDNode *metadata = function.getMetadata("notdec.register.returns");
      const unsigned fields = returnFieldCount(function);
      if (metadata == nullptr || AbiOutputs.empty()) {
        // 没有接口 metadata 时退回保守：所有字段都可能是 ABI 输出。
        for (unsigned index = 0; index < fields; ++index) {
          sinks.insert(index);
        }
      } else {
        for (const llvm::MDOperand &operand : metadata->operands()) {
          auto *entry = llvm::dyn_cast<llvm::MDNode>(operand.get());
          if (entry == nullptr || entry->getNumOperands() < 5) {
            continue;
          }
          auto index = mdUInt(entry, 0);
          auto *unitName = llvm::dyn_cast<llvm::MDString>(entry->getOperand(2));
          if (!index || unitName == nullptr) {
            continue;
          }
          if (AbiOutputs.count(unitName->getString().str()) != 0) {
            sinks.insert(static_cast<unsigned>(*index));
          }
        }
      }
      FixedReturnSinks[&function] = std::move(sinks);
    }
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

void Justifier::markAggregateField(llvm::Value *value, unsigned index) {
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
      markValue(select->getCondition());
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }
    if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(current)) {
      llvm::ArrayRef<unsigned> indices = extract->getIndices();
      if (indices.size() == 1 && indices.front() == index) {
        worklist.push_back(extract->getAggregateOperand());
      } else {
        markValue(current);
      }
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
    // load/argument/其它不透明 aggregate：保守整块。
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
    // 顶层字段敏感：phi/select/insertvalue 只传播被 extract 的那个顶层字段，
    // 不再把整个 aggregate 标 useful（否则一个 R8 读会点亮 11 个字段）。
    if (extract->getNumIndices() == 1) {
      markAggregateField(aggregate, extract->getIndices().front());
    } else {
      markValue(aggregate);
    }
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

void Justifier::initializeSinkSet() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration() || !isExternal(function)) {
      continue;
    }
    auto fixedIt = FixedReturnSinks.find(&function);
    if (fixedIt != FixedReturnSinks.end()) {
      for (unsigned index : fixedIt->second) {
        markReturn(&function, index);
      }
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

NativeInterfacePruningResult Justifier::run() {
  NativeInterfacePruningResult result;
  initializeSinkSet();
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
        ++result.Summary.RegisterReads;
        const bool useful = UsefulValues.count(&instruction) != 0;
        if (useful) {
          ++result.Summary.UsefulRegisterReads;
        } else {
          ++result.Summary.DeadRegisterReads;
        }
        std::vector<std::string> &examples =
            useful ? result.UsefulRegisterReadExamples
                   : result.DeadRegisterReadExamples;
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
    std::vector<unsigned> unusedParams;
    std::vector<unsigned> droppedReturns;
    if (!pinned) {
      auto paramsIt = UsefulParams.find(&function);
      const bool varArg = function.isVarArg();
      for (unsigned index = 0; index < function.arg_size(); ++index) {
        const bool useful = paramsIt != UsefulParams.end() &&
                            paramsIt->second.count(index) != 0;
        if (!useful && !varArg) {
          unusedParams.push_back(index);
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
    if (!pinned) {
      auto usefulIt = UsefulParams.find(&function);
      auto fedIt = FedParams.find(&function);
      if (usefulIt != UsefulParams.end()) {
        for (unsigned index : usefulIt->second) {
          if (fedIt == FedParams.end() ||
              fedIt->second.count(index) == 0) {
            ++result.Summary.UsefulUnfedParams;
          }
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
    result.Summary.UnusedParams += unusedParams.size();
    result.Summary.DroppedReturnFields += droppedReturns.size();
    if (!unusedParams.empty()) {
      result.UnusedParams[name] = std::move(unusedParams);
    }
    if (!droppedReturns.empty()) {
      result.DroppedReturns[name] = std::move(droppedReturns);
    }
    const uint64_t weight =
        (result.UnusedParams.count(name) == 0
             ? 0
             : result.UnusedParams[name].size()) +
        (result.DroppedReturns.count(name) == 0
             ? 0
             : result.DroppedReturns[name].size());
    if (weight != 0) {
      examples.emplace_back(weight, name,
                            result.UnusedParams.count(name) == 0
                                ? 0
                                : result.UnusedParams[name].size(),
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
        ",unused_params=" + std::to_string(droppedParams) +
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
                         " unused_params=" +
                         std::to_string(result.UnusedParams.count(name.str())
                                            ? result.UnusedParams[name.str()]
                                                  .size()
                                            : 0);
      result.Examples.push_back(std::move(info));
    }
  }
  for (llvm::Value *value : UsefulValues) {
    result.UsefulValues.insert(value);
  }
  return result;
}

} // namespace

NativeInterfacePruningResult analyzeNativeInterface(
    llvm::Module &module,
    const NativeInterfacePruningOptions &options) {
  Justifier justifier(module, options);
  return justifier.run();
}



namespace {

bool isDeadValueHelperName(llvm::StringRef name) {
  return name.starts_with("notdec.register.summary_") ||
         name.starts_with("notdec.unknown.") ||
         name.starts_with("notdec.reg.extract.") ||
         name.starts_with("notdec.reg.insert.") ||
         name.starts_with("notdec.partial_read.") ||
         name.starts_with("notdec.vararg.");
}

bool isRemovableDeadInstruction(const llvm::Instruction &instruction) {
  if (llvm::isa<llvm::LoadInst>(instruction)) {
    const auto &load = llvm::cast<llvm::LoadInst>(instruction);
    if (load.isVolatile()) {
      return false;
    }
    if (isRegisterGlobalPointer(load.getPointerOperand())) {
      return true;
    }
    const llvm::Value *underlying =
        llvm::getUnderlyingObject(load.getPointerOperand());
    auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(
        const_cast<llvm::Value *>(underlying));
    return alloca != nullptr &&
           alloca->getFunction() == load.getFunction();
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    llvm::Function *callee = call->getCalledFunction();
    return callee != nullptr && isDeadValueHelperName(callee->getName());
  }
  return llvm::isa<llvm::BinaryOperator>(instruction) ||
         llvm::isa<llvm::CastInst>(instruction) ||
         llvm::isa<llvm::GetElementPtrInst>(instruction) ||
         llvm::isa<llvm::SelectInst>(instruction) ||
         llvm::isa<llvm::PHINode>(instruction) ||
         llvm::isa<llvm::InsertValueInst>(instruction) ||
         llvm::isa<llvm::ExtractValueInst>(instruction) ||
         llvm::isa<llvm::ICmpInst>(instruction) ||
         llvm::isa<llvm::FCmpInst>(instruction) ||
         llvm::isa<llvm::FreezeInst>(instruction) ||
         llvm::isa<llvm::UnaryOperator>(instruction);
}

} // namespace

uint64_t eraseDeadInterfaceValueChains(
    llvm::Module &module, const NativeInterfacePruningResult &result) {
  uint64_t removed = 0;
  bool changed = true;
  while (changed) {
    changed = false;
    std::vector<llvm::Instruction *> dead;
    for (llvm::Function &function : module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &instruction : llvm::instructions(function)) {
        if (instruction.use_empty() &&
            result.UsefulValues.count(&instruction) == 0 &&
            isRemovableDeadInstruction(instruction)) {
          dead.push_back(&instruction);
        }
      }
    }
    for (llvm::Instruction *instruction : dead) {
      if (instruction->getParent() == nullptr ||
          !instruction->use_empty()) {
        continue;
      }
      instruction->eraseFromParent();
      ++removed;
      changed = true;
    }
  }
  return removed;
}

namespace {

llvm::Value *extractAggregateField(llvm::Value *value, unsigned index,
                                   llvm::Instruction *insertBefore) {
  if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(value)) {
    llvm::ArrayRef<unsigned> indices = insert->getIndices();
    if (!indices.empty() && indices.front() == index) {
      return insert->getInsertedValueOperand();
    }
    return extractAggregateField(insert->getAggregateOperand(), index,
                                 insertBefore);
  }
  return llvm::ExtractValueInst::Create(value, {index}, "agg.field",
                                        insertBefore);
}

} // namespace

uint64_t scalarizeAggregateExtracts(llvm::Module &module) {
  uint64_t changed = 0;
  bool localChanged = true;
  while (localChanged) {
    localChanged = false;
    for (llvm::Function &function : module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::BasicBlock &block : function) {
        std::vector<llvm::ExtractValueInst *> extracts;
        for (llvm::Instruction &instruction : block) {
          auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(&instruction);
          if (extract != nullptr && extract->getNumIndices() == 1) {
            extracts.push_back(extract);
          }
        }
        for (llvm::ExtractValueInst *extract : extracts) {
          if (extract->getParent() == nullptr) {
            continue;
          }
          unsigned index = extract->getIndices().front();
          llvm::Value *aggregate = extract->getAggregateOperand();
          if (auto *phi = llvm::dyn_cast<llvm::PHINode>(aggregate)) {
            auto *newPhi = llvm::PHINode::Create(
                extract->getType(), phi->getNumIncomingValues(),
                extract->getName() + ".field", phi);
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
              llvm::BasicBlock *incomingBlock = phi->getIncomingBlock(i);
              llvm::Value *incoming = extractAggregateField(
                  phi->getIncomingValue(i), index,
                  incomingBlock->getTerminator());
              newPhi->addIncoming(incoming, incomingBlock);
            }
            extract->replaceAllUsesWith(newPhi);
            extract->eraseFromParent();
            if (phi->use_empty()) {
              phi->eraseFromParent();
            }
            ++changed;
            localChanged = true;
          } else if (auto *select =
                         llvm::dyn_cast<llvm::SelectInst>(aggregate)) {
            llvm::Value *trueValue = extractAggregateField(
                select->getTrueValue(), index, select);
            llvm::Value *falseValue = extractAggregateField(
                select->getFalseValue(), index, select);
            auto *newSelect = llvm::SelectInst::Create(
                select->getCondition(), trueValue, falseValue,
                extract->getName() + ".field", select);
            extract->replaceAllUsesWith(newSelect);
            extract->eraseFromParent();
            if (select->use_empty()) {
              select->eraseFromParent();
            }
            ++changed;
            localChanged = true;
          } else if (auto *insert =
                         llvm::dyn_cast<llvm::InsertValueInst>(aggregate)) {
            llvm::Value *field =
                extractAggregateField(insert, index, extract);
            extract->replaceAllUsesWith(field);
            extract->eraseFromParent();
            ++changed;
            localChanged = true;
          }
        }
      }
    }
  }
  return changed;
}

NativeInterfacePruningApplySummary applyNativeInterfacePruning(
    llvm::Module &module, const NativeInterfacePruningResult &result,
    bool removeReturnFields, bool removeParams) {
  NativeInterfacePruningApplySummary summary;
  std::vector<llvm::Function *> functions;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      functions.push_back(&function);
    }
  }
  llvm::LLVMContext &context = module.getContext();
  for (llvm::Function *function : functions) {
    if (function->isDeclaration() || function->isVarArg() ||
        function->hasAddressTaken() ||
        isInterfacePruningExternallyVisible(*function)) {
      continue;
    }
    const std::string name = function->getName().str();
    llvm::Type *oldReturn = function->getReturnType();
    auto *oldStruct = llvm::dyn_cast<llvm::StructType>(oldReturn);
    const unsigned fieldCount =
        oldStruct != nullptr ? oldStruct->getNumElements()
                             : (oldReturn->isVoidTy() ? 0 : 1);
    std::set<unsigned> droppedReturns;
    if (removeReturnFields) {
      auto it = result.DroppedReturns.find(name);
      if (it != result.DroppedReturns.end()) {
        for (unsigned index : it->second) {
          if (index < fieldCount) {
            droppedReturns.insert(index);
          }
        }
      }
    }
    std::vector<unsigned> droppedParams;
    if (removeParams) {
      auto it = result.UnusedParams.find(name);
      if (it != result.UnusedParams.end()) {
        for (unsigned index : it->second) {
          if (index < function->arg_size() &&
              function->getArg(index)->use_empty()) {
            droppedParams.push_back(index);
          }
        }
      }
    }
    if (droppedReturns.empty() && droppedParams.empty()) {
      continue;
    }
    // 调用点校验：只改 direct call；返回 struct 只能被单层 extractvalue 使用；
    // 被裁字段的 extract 如果还有用户，保守保留该字段（不造 0/unknown）。
    bool callable = true;
    std::set<unsigned> usedDroppedReturns;
    for (llvm::User *user : function->users()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call == nullptr || call->getCalledFunction() != function ||
          llvm::isa<llvm::CallBrInst>(call) ||
          (llvm::isa<llvm::CallInst>(call) &&
           llvm::cast<llvm::CallInst>(call)->isMustTailCall())) {
        callable = false;
        break;
      }
      if (call->arg_size() != function->arg_size()) {
        callable = false;
        break;
      }
      if (!droppedReturns.empty()) {
        if (oldStruct == nullptr) {
          if (!call->use_empty()) {
            callable = false;
            break;
          }
        } else {
          for (llvm::User *callUser : call->users()) {
            auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(callUser);
            if (extract == nullptr || extract->getNumIndices() != 1) {
              callable = false;
              break;
            }
            unsigned index = extract->getIndices().front();
            if (droppedReturns.count(index) != 0 && !extract->use_empty()) {
              usedDroppedReturns.insert(index);
            }
          }
        }
      }
      if (!callable) {
        break;
      }
    }
    if (!callable) {
      ++summary.SkippedFunctions;
      continue;
    }
    for (unsigned index : usedDroppedReturns) {
      droppedReturns.erase(index);
    }
    if (droppedReturns.empty() && droppedParams.empty()) {
      continue;
    }
    std::vector<unsigned> keptReturns;
    std::vector<llvm::Type *> keptReturnTypes;
    llvm::Type *newReturn = oldReturn;
    bool changeReturn = !droppedReturns.empty();
    if (changeReturn) {
      for (unsigned index = 0; index < fieldCount; ++index) {
        if (droppedReturns.count(index) != 0) {
          continue;
        }
        keptReturns.push_back(index);
        keptReturnTypes.push_back(oldStruct == nullptr
                                      ? oldReturn
                                      : oldStruct->getElementType(index));
      }
      if (keptReturns.empty()) {
        newReturn = llvm::Type::getVoidTy(context);
      } else if (keptReturns.size() == 1) {
        newReturn = keptReturnTypes.front();
      } else {
        newReturn = llvm::StructType::get(context, keptReturnTypes);
      }
      if (newReturn == oldReturn) {
        changeReturn = false;
      }
    }
    std::vector<unsigned> keptParams;
    std::vector<llvm::Type *> newParamTypes;
    for (unsigned index = 0; index < function->arg_size(); ++index) {
      if (std::find(droppedParams.begin(), droppedParams.end(), index) !=
          droppedParams.end()) {
        continue;
      }
      keptParams.push_back(index);
      newParamTypes.push_back(function->getArg(index)->getType());
    }
    const bool changeParams = keptParams.size() != function->arg_size();
    if (!changeReturn && !changeParams) {
      continue;
    }
    llvm::FunctionType *newType = llvm::FunctionType::get(
        newReturn, newParamTypes, function->isVarArg());
    llvm::Function *newFunction = createReplacementFunction(*function, *newType);
    std::vector<unsigned> metadataReturns = keptReturns;
    if (!changeReturn) {
      metadataReturns.clear();
      for (unsigned index = 0; index < fieldCount; ++index) {
        metadataReturns.push_back(index);
      }
    }
    remapRegisterInterfaceMetadata(*function, *newFunction, keptParams,
                                   metadataReturns);
    if (function->hasPersonalityFn()) {
      newFunction->setPersonalityFn(function->getPersonalityFn());
    }
    newFunction->setSection(function->getSection());
    newFunction->setVisibility(function->getVisibility());
    newFunction->setDLLStorageClass(function->getDLLStorageClass());
    newFunction->setUnnamedAddr(function->getUnnamedAddr());
    if (function->hasGC()) {
      newFunction->setGC(function->getGC());
    }
    newFunction->setDSOLocal(function->isDSOLocal());
    newFunction->setAlignment(function->getAlign());
    if (changeParams) {
      llvm::AttributeList oldAttrs = function->getAttributes();
      llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
      for (unsigned oldIndex : keptParams) {
        paramAttrs.push_back(oldAttrs.getParamAttrs(oldIndex));
      }
      newFunction->setAttributes(llvm::AttributeList::get(
          context, oldAttrs.getFnAttrs(), oldAttrs.getRetAttrs(),
          paramAttrs));
    }
    newFunction->splice(newFunction->begin(), function);
    for (size_t newIndex = 0; newIndex < keptParams.size(); ++newIndex) {
      function->getArg(keptParams[newIndex])
          ->replaceAllUsesWith(newFunction->getArg(newIndex));
    }
    if (changeReturn) {
      for (llvm::BasicBlock &block : *newFunction) {
        auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
        if (ret == nullptr || ret->getReturnValue() == nullptr) {
          continue;
        }
        llvm::IRBuilder<> builder(ret);
        llvm::Value *oldValue = ret->getReturnValue();
        std::vector<llvm::Value *> values;
        for (unsigned index : keptReturns) {
          values.push_back(oldStruct == nullptr
                               ? oldValue
                               : builder.CreateExtractValue(
                                     oldValue, {index}, "iface.ret"));
        }
        if (newReturn->isVoidTy()) {
          builder.CreateRetVoid();
        } else if (keptReturns.size() == 1) {
          builder.CreateRet(values.front());
        } else {
          llvm::Value *aggregate = llvm::Constant::getNullValue(newReturn);
          for (size_t position = 0; position < values.size(); ++position) {
            aggregate = builder.CreateInsertValue(
                aggregate, values[position],
                {static_cast<unsigned>(position)}, "iface.ret");
          }
          builder.CreateRet(aggregate);
        }
        ret->eraseFromParent();
      }
    }
    std::vector<llvm::CallBase *> calls;
    for (llvm::User *user : function->users()) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        calls.push_back(call);
      }
    }
    for (llvm::CallBase *oldCall : calls) {
      llvm::SmallVector<llvm::Value *, 8> arguments;
      for (unsigned oldIndex : keptParams) {
        arguments.push_back(oldCall->getArgOperand(oldIndex));
      }
      llvm::IRBuilder<> builder(oldCall);
      llvm::CallBase *newCall = nullptr;
      if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(oldCall)) {
        newCall = builder.CreateInvoke(newFunction, invoke->getNormalDest(),
                                       invoke->getUnwindDest(), arguments, "");
      } else {
        newCall = builder.CreateCall(newFunction, arguments, "");
      }
      newCall->setCallingConv(oldCall->getCallingConv());
      if (auto *oldCallInst = llvm::dyn_cast<llvm::CallInst>(oldCall)) {
        if (auto *newCallInst = llvm::dyn_cast<llvm::CallInst>(newCall)) {
          newCallInst->setTailCallKind(oldCallInst->getTailCallKind());
        }
      }
      llvm::AttributeList oldAttrs = oldCall->getAttributes();
      llvm::SmallVector<llvm::AttributeSet, 8> callParamAttrs;
      for (unsigned oldIndex : keptParams) {
        callParamAttrs.push_back(oldAttrs.getParamAttrs(oldIndex));
      }
      newCall->setAttributes(llvm::AttributeList::get(
          context, oldAttrs.getFnAttrs(), oldAttrs.getRetAttrs(),
          callParamAttrs));
      newCall->copyMetadata(*oldCall);
      newCall->setDebugLoc(oldCall->getDebugLoc());
      if (changeReturn) {
        std::vector<std::pair<llvm::ExtractValueInst *, llvm::Value *>>
            replacedExtracts;
        std::vector<llvm::ExtractValueInst *> droppedExtracts;
        // 先快照 oldCall 的 users：循环里擦 dropped extract 会改 use-list，
        // 直接 range-for oldCall->users() 是 use-after-free（大 shape 下必现）。
        std::vector<llvm::User *> callUsers;
        for (llvm::User *callUser : oldCall->users()) {
          callUsers.push_back(callUser);
        }
        for (llvm::User *callUser : callUsers) {
          auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(callUser);
          if (extract == nullptr || extract->getNumIndices() != 1) {
            continue;
          }
          unsigned oldIndex = extract->getIndices().front();
          auto position =
              std::find(keptReturns.begin(), keptReturns.end(), oldIndex);
          if (position != keptReturns.end()) {
            if (keptReturns.size() == 1) {
              replacedExtracts.emplace_back(extract, newCall);
            } else {
              unsigned newIndex = static_cast<unsigned>(
                  std::distance(keptReturns.begin(), position));
              llvm::Value *newExtract = llvm::ExtractValueInst::Create(
                  newCall, {newIndex}, extract->getName() + ".iface", extract);
              replacedExtracts.emplace_back(extract, newExtract);
            }
          } else {
            droppedExtracts.push_back(extract);
          }
        }
        for (llvm::ExtractValueInst *extract : droppedExtracts) {
          extract->eraseFromParent();
        }
        for (auto &[extract, replacement] : replacedExtracts) {
          extract->replaceAllUsesWith(replacement);
          extract->eraseFromParent();
        }
      }
      if (!oldCall->getType()->isVoidTy()) {
        oldCall->replaceAllUsesWith(newCall);
      }
      oldCall->eraseFromParent();
    }
    function->eraseFromParent();
    ++summary.FunctionsRebuilt;
    summary.ReturnFieldsRemoved +=
        changeReturn ? fieldCount - keptReturns.size() : 0;
    summary.ParamsRemoved += droppedParams.size();
  }
  return summary;
}

void printNativeInterfacePruning(const NativeInterfacePruningResult &result,
                                 llvm::raw_ostream &os) {
  const NativeInterfacePruningSummary &summary = result.Summary;
  os << "Native interface pruning: functions=" << summary.Functions
     << " params=" << summary.Params
     << " useful_params=" << summary.UsefulParams
     << " fed_params=" << summary.FedParams
     << " useful_unfed_params=" << summary.UsefulUnfedParams
     << " unused_params=" << summary.UnusedParams
     << " return_fields=" << summary.ReturnFields
     << " useful_returns=" << summary.UsefulReturnFields
     << " dropped_returns=" << summary.DroppedReturnFields
     << " register_reads=" << summary.RegisterReads
     << " useful_register_reads=" << summary.UsefulRegisterReads
     << " dead_register_reads=" << summary.DeadRegisterReads << "\n";
  const size_t limit = std::min<size_t>(result.Examples.size(), 8);
  if (limit != 0) {
    os << "  examples:";
    for (size_t index = 0; index < limit; ++index) {
      os << " " << result.Examples[index];
    }
    os << "\n";
  }
}

} // namespace notdec::bin2llvm
