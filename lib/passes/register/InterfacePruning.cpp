#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"
#include "notdec-bin2llvm/passes/register/RegisterReadProvenance.h"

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
#include "llvm/IR/Metadata.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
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
  llvm::DenseSet<llvm::Value *> UsefulValues;
  std::set<llvm::Function *> UnusedVarArgFunctions;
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
    if (!external && !hasExternalAbiConvention(function) &&
        function.isVarArg() &&
        classifyVarArgFunction(function).Kind ==
            VarArgConsumptionKind::Unused) {
      UnusedVarArgFunctions.insert(&function);
    }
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
      markValue(select->getCondition());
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
      markValue(select->getCondition());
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
        if (auto *indirectbr =
                llvm::dyn_cast<llvm::IndirectBrInst>(&instruction)) {
          markValue(indirectbr->getAddress());
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
          // 非 volatile/atomic 的 load 只在结果被需要时处理指针；带副作用
          // 的 load 的地址本身是观察点。
          if (load->isVolatile() || load->isAtomic()) {
            markValue(load->getPointerOperand());
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
          llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr && !callee->isDeclaration() &&
              callee->isVarArg() &&
              !isNotDecRegisterHelperCall(*call) &&
              UnusedVarArgFunctions.count(callee) == 0) {
            // 内部 vararg callee 的尾参没有命名形参，消费是动态的；按 ABI 边界
            // 当根处理（函数体重建时也要原样保留这些尾参）。
            for (unsigned index = callee->arg_size();
                 index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
          }
          if (llvm::isa<llvm::CallBrInst>(call)) {
            // callbr（inline asm 等）：callee 语义不可分析，所有实参都当根。
            for (unsigned index = 0; index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
            markValue(call->getCalledOperand());
            continue;
          }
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

NativeInterfacePruningResult Justifier::run() {
  NativeInterfacePruningResult result;
  initializeSinkSet();
  drainWorklist();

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
  for (llvm::Function *fn : UnusedVarArgFunctions) {
    result.PrunedVarArgTails.insert(fn->getName().str());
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
    result.Summary.UsefulParams +=
        UsefulParams.count(&function) == 0
            ? 0
            : static_cast<uint64_t>(UsefulParams[&function].size());
    result.Summary.UsefulReturnFields +=
        UsefulReturns.count(&function) == 0
            ? 0
            : static_cast<uint64_t>(UsefulReturns[&function].size());
    result.Summary.UnusedParams += unusedParams.size();
    result.Summary.DroppedReturnFields += droppedReturns.size();
    std::vector<unsigned> keptParams;
    for (unsigned index = 0; index < function.arg_size(); ++index) {
      if (std::find(unusedParams.begin(), unusedParams.end(), index) ==
          unusedParams.end()) {
        keptParams.push_back(index);
      }
    }
    std::vector<unsigned> keptReturns;
    for (unsigned index = 0; index < returnFieldCount(function); ++index) {
      if (std::find(droppedReturns.begin(), droppedReturns.end(), index) ==
          droppedReturns.end()) {
        keptReturns.push_back(index);
      }
    }
    result.KeptParams[name] = std::move(keptParams);
    result.KeptReturns[name] = std::move(keptReturns);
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

struct MaterializeFunction {
  llvm::Function *Old = nullptr;
  llvm::Function *New = nullptr;
  std::vector<unsigned> KeptParams;
  std::vector<unsigned> KeptReturns;
};

class FunctionMaterializer {
public:
  FunctionMaterializer(
      llvm::Module &module, const NativeInterfacePruningResult &result,
      MaterializeFunction &info,
      const std::map<llvm::Function *, llvm::Function *> &newFunctions,
      const std::map<llvm::Function *, std::vector<unsigned>> &keptParamsOf,
      const std::map<llvm::Function *, std::vector<unsigned>> &keptReturnsOf,
      const std::set<llvm::Function *> &prunedVarArgTailsOf)
      : Module(module), Result(result), Info(info), NewFunctions(newFunctions),
        KeptParamsOf(keptParamsOf), KeptReturnsOf(keptReturnsOf),
        PrunedVarArgTailsOf(prunedVarArgTailsOf) {}

  void run();

private:
  llvm::Module &Module;
  const NativeInterfacePruningResult &Result;
  MaterializeFunction &Info;
  const std::map<llvm::Function *, llvm::Function *> &NewFunctions;
  const std::map<llvm::Function *, std::vector<unsigned>> &KeptParamsOf;
  const std::map<llvm::Function *, std::vector<unsigned>> &KeptReturnsOf;
  const std::set<llvm::Function *> &PrunedVarArgTailsOf;
  std::map<const llvm::BasicBlock *, llvm::BasicBlock *> Blocks;
  llvm::ValueToValueMapTy VMap;
  std::map<const llvm::Instruction *, unsigned> OldOrder;
  std::map<const llvm::BasicBlock *, std::map<unsigned, llvm::Instruction *>>
      BlockClones;
  std::map<std::pair<const llvm::Value *, unsigned>, llvm::Value *>
      FieldValues;

  bool shouldClone(const llvm::Instruction &instruction) const;
  llvm::Value *materializeValue(llvm::Value *value, const llvm::BasicBlock *currentOld,
                      llvm::Instruction *insertBefore);
  llvm::Value *materializeField(llvm::Value *value, unsigned field,
                           llvm::BasicBlock *insertBlock,
                           llvm::Instruction *insertBefore);
  llvm::Instruction *clonePlain(llvm::Instruction &instruction,
                                llvm::Instruction *insertBefore);
  llvm::CallBase *cloneCall(llvm::CallBase &call,
                            llvm::Instruction *insertBefore);
  llvm::Value *cloneExtract(llvm::ExtractValueInst &extract,
                            llvm::Instruction *insertBefore);
  llvm::PHINode *clonePhi(llvm::PHINode &phi);
  void cloneTerminator(llvm::Instruction &terminator,
                       const llvm::BasicBlock &oldBlock);
  void materializeMissingOperands();
  void remapClonedOperands();
  void remapInstructionMetadata();
  llvm::Function *mapCallee(llvm::Function *oldCallee) const;
  llvm::Value *insertValue(llvm::Value *created, llvm::BasicBlock *block,
                           llvm::Instruction *insertBefore);
  void insertCloned(llvm::Instruction *clone, const llvm::Instruction &oldInst,
                    llvm::BasicBlock *block,
                    llvm::Instruction *insertBefore);
};

llvm::Value *FunctionMaterializer::insertValue(llvm::Value *created,
                                               llvm::BasicBlock *block,
                                               llvm::Instruction *insertBefore) {
  auto *instruction = llvm::cast<llvm::Instruction>(created);
  // insertBefore 可能属于另一块（逐字段填充 phi 入边时会带着前驱的终结符往
  // 下传）。跨块时按 block 自己的位置收尾，否则会把指令插进错误的块，
  // 造成"Instruction does not dominate all uses"。
  if (insertBefore != nullptr && insertBefore->getParent() != block) {
    insertBefore = nullptr;
  }
  if (insertBefore != nullptr) {
    instruction->insertBefore(insertBefore);
  } else if (llvm::Instruction *terminator = block->getTerminator()) {
    instruction->insertBefore(terminator);
  } else {
    instruction->insertInto(block, block->end());
  }
  return created;
}

void FunctionMaterializer::insertCloned(
    llvm::Instruction *clone, const llvm::Instruction &oldInst,
    llvm::BasicBlock *block, llvm::Instruction *insertBefore) {
  // 克隆一律按"旧指令在旧块里的相对顺序"落位。不能用 insertBefore：
  // 逐字段填充 phi 入边 / ret 时会带着插入点做 DFS 式按需克隆，同一个块里的
  // 多条克隆会被依次塞到插入点前面，块内顺序变成 DFS 序（被依赖的定义可能
  // 排在用它之后），导致 "Instruction does not dominate all uses"。
  // 按旧顺序号落位既保持块内支配关系，也保证被拉进来的定义仍在本块原位。
  unsigned index = OldOrder.at(&oldInst);
  (void)insertBefore;
  auto &clones = BlockClones[block];
  auto next = clones.upper_bound(index);
  if (next != clones.end()) {
    clone->insertBefore(next->second);
  } else if (llvm::Instruction *terminator = block->getTerminator()) {
    clone->insertBefore(terminator);
  } else {
    clone->insertInto(block, block->end());
  }
  BlockClones[block][index] = clone;
}

bool FunctionMaterializer::shouldClone(
    const llvm::Instruction &instruction) const {
  if (instruction.isTerminator()) {
    return false;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    if (auto *callee = call->getCalledFunction()) {
      llvm::StringRef name = callee->getName();
      const bool deadHelper =
          name.starts_with("notdec.unknown.") ||
          name.starts_with("notdec.vararg_unknown") ||
          name.starts_with("notdec.register.summary_clobber") ||
          name.starts_with("notdec.partial_read.") ||
          name.starts_with("notdec.partial_write.") ||
          name.starts_with("notdec.reg.extract.") ||
          name.starts_with("notdec.reg.insert.") ||
          name.starts_with("notdec.register.summary_");
      if (deadHelper && call->use_empty() &&
          Result.UsefulValues.count(call) == 0) {
        return false;
      }
    }
    return true;
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
    if (storeIsObservableSink(*store)) {
      return true;
    }
    const llvm::Value *underlying =
        llvm::getUnderlyingObject(store->getPointerOperand());
    auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(
        const_cast<llvm::Value *>(underlying));
    if (alloca == nullptr || alloca->getFunction() != store->getFunction()) {
      return true;
    }
    // 本地栈槽的 store 只有在栈槽被读过时才必须保留；没人读的栈槽
    // 是死 store，可以连同值一起丢。
    llvm::SmallVector<const llvm::Value *, 8> worklist{alloca};
    llvm::SmallPtrSet<const llvm::Value *, 16> seen;
    while (!worklist.empty()) {
      const llvm::Value *value = worklist.pop_back_val();
      if (!seen.insert(value).second) {
        continue;
      }
      for (const llvm::User *user : value->users()) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
          if (load->isVolatile() || load->isAtomic() ||
              Result.UsefulValues.count(load) != 0) {
            return true;
          }
        }
        if (llvm::isa<llvm::GetElementPtrInst>(user) ||
            llvm::isa<llvm::BitCastInst>(user) ||
            llvm::isa<llvm::AddrSpaceCastInst>(user)) {
          worklist.push_back(user);
        }
      }
    }
    return false;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    return load->isVolatile() || load->isAtomic() ||
           Result.UsefulValues.count(&instruction) != 0;
  }
  if (llvm::isa<llvm::FenceInst>(instruction)) {
    return true;
  }
  if (llvm::isa<llvm::PHINode>(instruction) ||
      llvm::isa<llvm::SelectInst>(instruction)) {
    // 整块使用的 phi/select 由主循环克隆；只被 extract 的走 materializeField
    // 逐字段函数体重建（它们不在 UsefulValues 里）。
    return Result.UsefulValues.count(&instruction) != 0;
  }
  return Result.UsefulValues.count(&instruction) != 0;
}

llvm::Function *FunctionMaterializer::mapCallee(
    llvm::Function *oldCallee) const {
  if (oldCallee == nullptr) {
    return nullptr;
  }
  auto it = NewFunctions.find(oldCallee);
  return it == NewFunctions.end() ? oldCallee : it->second;
}

llvm::PHINode *FunctionMaterializer::clonePhi(llvm::PHINode &phi) {
  auto it = VMap.find(&phi);
  if (it != VMap.end()) {
    return llvm::cast<llvm::PHINode>(it->second);
  }
  llvm::BasicBlock *block = Blocks.at(phi.getParent());
  auto *newPhi = llvm::cast<llvm::PHINode>(phi.clone());
  insertCloned(newPhi, phi, block, block->getFirstNonPHI());
  VMap[&phi] = newPhi;
  return newPhi;
}

llvm::Value *FunctionMaterializer::cloneExtract(
    llvm::ExtractValueInst &extract, llvm::Instruction *insertBefore) {
  auto it = VMap.find(&extract);
  if (it != VMap.end()) {
    return it->second;
  }
  llvm::Value *aggregate = extract.getAggregateOperand();
  llvm::BasicBlock *insertBlock = Blocks.at(extract.getParent());
  if (llvm::isa<llvm::PHINode>(aggregate) ||
      llvm::isa<llvm::SelectInst>(aggregate) ||
      llvm::isa<llvm::InsertValueInst>(aggregate)) {
    unsigned oldIndex = extract.getNumIndices() == 1
                            ? extract.getIndices().front()
                            : 0;
    if (extract.getNumIndices() != 1) {
      llvm::report_fatal_error(
          "interface materialization: multi-index extract");
    }
    llvm::Value *field =
        materializeField(aggregate, oldIndex, insertBlock, insertBefore);
    VMap[&extract] = field;
    return field;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(aggregate)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() &&
        NewFunctions.count(callee) != 0 &&
        KeptReturnsOf.count(callee) != 0) {
      const auto &keptReturns = KeptReturnsOf.at(callee);
      unsigned oldIndex = extract.getNumIndices() == 1
                              ? extract.getIndices().front()
                              : 0;
      auto position =
          std::find(keptReturns.begin(), keptReturns.end(), oldIndex);
      if (position == keptReturns.end()) {
        llvm::errs() << "materialize: dropped field needed: fn="
                     << extract.getFunction()->getName()
                     << " callee=" << (callee ? callee->getName() : "<null>")
                     << " index=" << oldIndex << " kept=[";
        for (unsigned kept : keptReturns) {
          llvm::errs() << kept << ",";
        }
        llvm::errs() << "] call=" << *call << "\n";
        llvm::report_fatal_error(
            "interface materialization: needed dropped return field");
      }
      llvm::Value *newCall = materializeValue(call, extract.getParent(), insertBefore);
      if (keptReturns.size() == 1) {
        VMap[&extract] = newCall;
        return newCall;
      }
      auto *newExtract = llvm::ExtractValueInst::Create(
          newCall,
          {static_cast<unsigned>(
              std::distance(keptReturns.begin(), position))},
          extract.getName() + ".m");
      insertCloned(newExtract, extract, insertBlock, insertBefore);
      newExtract->copyMetadata(extract);
      newExtract->setDebugLoc(extract.getDebugLoc());
      VMap[&extract] = newExtract;
      return newExtract;
    }
  }
  llvm::Value *newAggregate =
      materializeValue(aggregate, extract.getParent(), insertBefore);
  auto *newExtract = llvm::ExtractValueInst::Create(
      newAggregate, extract.getIndices(), extract.getName() + ".m");
  insertCloned(newExtract, extract, insertBlock, insertBefore);
  newExtract->copyMetadata(extract);
  newExtract->setDebugLoc(extract.getDebugLoc());
  VMap[&extract] = newExtract;
  return newExtract;
}

llvm::CallBase *FunctionMaterializer::cloneCall(
    llvm::CallBase &call, llvm::Instruction *insertBefore) {
  auto it = VMap.find(&call);
  if (it != VMap.end()) {
    return llvm::cast<llvm::CallBase>(it->second);
  }
  llvm::Function *oldCallee = call.getCalledFunction();
  llvm::Function *newCallee = nullptr;
  llvm::SmallVector<llvm::Value *, 8> arguments;
  const bool internal =
      oldCallee != nullptr && !oldCallee->isDeclaration() &&
      NewFunctions.count(oldCallee) != 0;
  if (internal) {
    newCallee = NewFunctions.at(oldCallee);
    const auto &keptParams = KeptParamsOf.at(oldCallee);
    for (unsigned index : keptParams) {
      arguments.push_back(call.getArgOperand(index));
    }
    if (oldCallee->isVarArg() &&
        PrunedVarArgTailsOf.count(oldCallee) == 0) {
      for (unsigned index = oldCallee->arg_size(); index < call.arg_size();
           ++index) {
        arguments.push_back(call.getArgOperand(index));
      }
    }
  } else {
    for (unsigned index = 0; index < call.arg_size(); ++index) {
      arguments.push_back(call.getArgOperand(index));
    }
  }
  llvm::BasicBlock *insertBlock = Blocks.at(call.getParent());
  llvm::Value *calledOperand = call.getCalledOperand();
  llvm::CallBase *newCall = nullptr;
  if (llvm::isa<llvm::CallBrInst>(call)) {
    llvm::report_fatal_error(
        "interface materialization: callbr is not supported yet");
  }
  if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(&call)) {
    llvm::BasicBlock *normal = Blocks.at(invoke->getNormalDest());
    llvm::BasicBlock *unwind = Blocks.at(invoke->getUnwindDest());
    if (newCallee != nullptr) {
      newCall = llvm::InvokeInst::Create(newCallee, normal, unwind, arguments);
    } else {
      newCall = llvm::InvokeInst::Create(call.getFunctionType(),
                                         calledOperand, normal, unwind,
                                         arguments);
    }
  } else if (newCallee != nullptr) {
    newCall = llvm::CallInst::Create(newCallee, arguments);
  } else {
    newCall = llvm::CallInst::Create(call.getFunctionType(), calledOperand,
                                     arguments);
  }
  insertCloned(newCall, call, insertBlock, insertBefore);
  newCall->setCallingConv(call.getCallingConv());
  if (auto *oldCallInst = llvm::dyn_cast<llvm::CallInst>(&call)) {
    if (auto *newCallInst = llvm::dyn_cast<llvm::CallInst>(newCall)) {
      newCallInst->setTailCallKind(oldCallInst->getTailCallKind());
    }
  }
  llvm::AttributeList oldAttrs = call.getAttributes();
  if (internal) {
    const auto &keptParams = KeptParamsOf.at(oldCallee);
    llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
    for (unsigned index : keptParams) {
      paramAttrs.push_back(oldAttrs.getParamAttrs(index));
    }
    if (!oldCallee->isVarArg() ||
        PrunedVarArgTailsOf.count(oldCallee) == 0) {
      for (unsigned index = oldCallee->arg_size(); index < call.arg_size();
           ++index) {
        paramAttrs.push_back(oldAttrs.getParamAttrs(index));
      }
    }
    newCall->setAttributes(llvm::AttributeList::get(
        Module.getContext(), oldAttrs.getFnAttrs(), oldAttrs.getRetAttrs(),
        paramAttrs));
  } else {
    newCall->setAttributes(oldAttrs);
  }
  newCall->copyMetadata(call);
  newCall->setDebugLoc(call.getDebugLoc());
  VMap[&call] = newCall;
  return newCall;
}

llvm::Instruction *FunctionMaterializer::clonePlain(
    llvm::Instruction &instruction, llvm::Instruction *insertBefore) {
  auto it = VMap.find(&instruction);
  if (it != VMap.end()) {
    return llvm::cast<llvm::Instruction>(it->second);
  }
  llvm::Instruction *clone = instruction.clone();
  VMap[&instruction] = clone;
  insertCloned(clone, instruction, Blocks.at(instruction.getParent()),
               insertBefore);
  return clone;
}

llvm::Value *FunctionMaterializer::materializeValue(
    llvm::Value *value, const llvm::BasicBlock *currentOld,
    llvm::Instruction *insertBefore) {
  if (value == nullptr) {
    return nullptr;
  }
  if (llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::GlobalValue>(value) ||
      llvm::isa<llvm::BasicBlock>(value) ||
      llvm::isa<llvm::MetadataAsValue>(value)) {
    return value;
  }
  auto it = VMap.find(value);
  if (it != VMap.end()) {
    return it->second;
  }
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
    llvm::errs() << "materialize: needed dropped argument: fn="
                 << Info.New->getName() << " arg=" << argument->getArgNo()
                 << " argfn=" << argument->getParent()->getName()
                 << " kept=[";
    for (unsigned kept : Info.KeptParams) {
      llvm::errs() << kept << ",";
    }
    llvm::errs() << "] value=" << *argument << " users:";
    for (const llvm::User *user : argument->users()) {
      if (const auto *userInst = llvm::dyn_cast<llvm::Instruction>(user)) {
        llvm::errs() << " [" << userInst->getOpcodeName()
                     << " useful=" << (Result.UsefulValues.count(userInst) != 0)
                     << " in " << userInst->getFunction()->getName() << "]";
      } else {
        llvm::errs() << " [?]";
      }
    }
    llvm::errs() << "\n";
    llvm::report_fatal_error(
        "interface materialization: needed a dropped argument");
  }
  auto *instruction = llvm::dyn_cast<llvm::Instruction>(value);
  if (instruction == nullptr) {
    return value;
  }
  llvm::Instruction *before = insertBefore;
  if (instruction->getParent() != currentOld) {
    before = nullptr;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(instruction)) {
    return clonePhi(*phi);
  }
  if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(instruction)) {
    return cloneExtract(*extract, before);
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(instruction)) {
    return cloneCall(*call, before);
  }
  return clonePlain(*instruction, before);
}

llvm::Value *FunctionMaterializer::materializeField(
    llvm::Value *value, unsigned field, llvm::BasicBlock *insertBlock,
    llvm::Instruction *insertBefore) {
  if (value == nullptr) {
    return nullptr;
  }
  llvm::Value *base = value;
  while (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(base)) {
    if (insert->getNumIndices() == 1 && insert->getIndices().front() == field) {
      return materializeValue(insert->getInsertedValueOperand(),
                    insert->getParent(), insertBefore);
    }
    base = insert->getAggregateOperand();
  }
  auto key = std::make_pair(base, field);
  if (!base->getType()->isStructTy()) {
    // 标量返回：唯一的“字段 0”就是值本身，不能对 i64 做 extractvalue。
    llvm::Value *scalar =
        materializeValue(base, llvm::dyn_cast<llvm::Instruction>(base) == nullptr
                         ? nullptr
                         : llvm::cast<llvm::Instruction>(base)->getParent(),
               insertBefore);
    FieldValues[key] = scalar;
    return scalar;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(base)) {
    auto cacheIt = FieldValues.find(key);
    if (cacheIt != FieldValues.end()) {
      return cacheIt->second;
    }
    llvm::BasicBlock *phiBlock = Blocks.at(phi->getParent());
    auto *newPhi = llvm::PHINode::Create(
        llvm::cast<llvm::StructType>(phi->getType())->getElementType(field),
        phi->getNumIncomingValues(), phi->getName() + ".f" +
                                         std::to_string(field));
    insertValue(newPhi, phiBlock, phiBlock->getFirstNonPHI());
    FieldValues[key] = newPhi;
    for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
      llvm::BasicBlock *oldPred = phi->getIncomingBlock(index);
      llvm::BasicBlock *newPred = Blocks.at(oldPred);
      llvm::Value *incoming =
          materializeField(phi->getIncomingValue(index), field, newPred,
                      newPred->getTerminator());
      newPhi->addIncoming(incoming, newPred);
    }
    return newPhi;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(base)) {
    auto cacheIt = FieldValues.find(key);
    if (cacheIt != FieldValues.end()) {
      return cacheIt->second;
    }
    llvm::Value *condition =
        materializeValue(select->getCondition(), select->getParent(), insertBefore);
    llvm::Value *trueValue =
        materializeField(select->getTrueValue(), field, insertBlock, insertBefore);
    llvm::Value *falseValue =
        materializeField(select->getFalseValue(), field, insertBlock, insertBefore);
    auto *newSelect = llvm::SelectInst::Create(
        condition, trueValue, falseValue,
        select->getName() + ".f" + std::to_string(field));
    insertValue(newSelect, insertBlock, insertBefore);
    FieldValues[key] = newSelect;
    return newSelect;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(base)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() &&
        NewFunctions.count(callee) != 0 &&
        KeptReturnsOf.count(callee) != 0) {
      const auto &keptReturns = KeptReturnsOf.at(callee);
      auto position = std::find(keptReturns.begin(), keptReturns.end(), field);
      if (position == keptReturns.end()) {
        llvm::errs() << "materialize: dropped field needed (field): fn="
                     << call->getFunction()->getName() << " callee="
                     << (callee ? callee->getName() : "<null>")
                     << " index=" << field << " kept=[";
        for (unsigned kept : keptReturns) {
          llvm::errs() << kept << ",";
        }
        llvm::errs() << "] call=" << *call << "\n";
        llvm::report_fatal_error(
            "interface materialization: needed dropped return field");
      }
      llvm::Value *newCall = materializeValue(call, call->getParent(), insertBefore);
      if (keptReturns.size() == 1) {
        return newCall;
      }
      // 不跨块缓存：extract 必须插在真正使用它的块里（phi 的每个前驱边）。
      auto *newExtract = llvm::ExtractValueInst::Create(
          newCall,
          {static_cast<unsigned>(
              std::distance(keptReturns.begin(), position))},
          "iface.field");
      insertValue(newExtract, insertBlock, insertBefore);
      return newExtract;
    }
  }
  const llvm::BasicBlock *baseOldBlock = nullptr;
  if (auto *baseInst = llvm::dyn_cast<llvm::Instruction>(base)) {
    baseOldBlock = baseInst->getParent();
  }
  llvm::Value *aggregate = materializeValue(base, baseOldBlock, insertBefore);
  auto *newExtract = llvm::ExtractValueInst::Create(aggregate, {field},
                                                    "iface.field");
  insertValue(newExtract, insertBlock, insertBefore);
  return newExtract;
}

void FunctionMaterializer::cloneTerminator(
    llvm::Instruction &terminator, const llvm::BasicBlock &oldBlock) {
  llvm::BasicBlock *newBlock = Blocks.at(&oldBlock);
  if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&terminator)) {
    llvm::SmallVector<llvm::Value *, 8> fields;
    for (unsigned field : Info.KeptReturns) {
      fields.push_back(materializeField(ret->getReturnValue(), field, newBlock,
                                   nullptr));
    }
    llvm::IRBuilder<> builder(newBlock);
    llvm::Instruction *newRet = nullptr;
    if (Info.KeptReturns.empty()) {
      newRet = builder.CreateRetVoid();
    } else if (Info.KeptReturns.size() == 1) {
      newRet = builder.CreateRet(fields.front());
    } else {
      llvm::Value *aggregate =
          llvm::Constant::getNullValue(Info.New->getReturnType());
      for (size_t index = 0; index < fields.size(); ++index) {
        aggregate = builder.CreateInsertValue(
            aggregate, fields[index], {static_cast<unsigned>(index)},
            "iface.ret");
      }
      newRet = builder.CreateRet(aggregate);
    }
    newRet->copyMetadata(terminator);
    newRet->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(&terminator)) {
    cloneCall(*invoke, nullptr);
    return;
  }
  if (auto *callbr = llvm::dyn_cast<llvm::CallBrInst>(&terminator)) {
    (void)callbr;
    llvm::report_fatal_error(
        "interface materialization: callbr is not supported yet");
  }
  if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&terminator)) {
    llvm::IRBuilder<> builder(newBlock);
    llvm::Instruction *newBranch = nullptr;
    if (branch->isUnconditional()) {
      newBranch = builder.CreateBr(Blocks.at(branch->getSuccessor(0)));
    } else {
      llvm::Value *condition = branch->getCondition();
      newBranch = builder.CreateCondBr(condition,
                                       Blocks.at(branch->getSuccessor(0)),
                                       Blocks.at(branch->getSuccessor(1)));
    }
    newBranch->copyMetadata(terminator);
    newBranch->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(&terminator)) {
    llvm::Value *condition = switchInst->getCondition();
    llvm::IRBuilder<> builder(newBlock);
    auto *newSwitch = builder.CreateSwitch(condition,
                                           Blocks.at(switchInst->getDefaultDest()),
                                           switchInst->getNumCases());
    for (auto &caseEntry : switchInst->cases()) {
      newSwitch->addCase(caseEntry.getCaseValue(),
                         Blocks.at(caseEntry.getCaseSuccessor()));
    }
    newSwitch->copyMetadata(terminator);
    newSwitch->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *indirect = llvm::dyn_cast<llvm::IndirectBrInst>(&terminator)) {
    llvm::Value *address = indirect->getAddress();
    llvm::IRBuilder<> builder(newBlock);
    auto *newBr = builder.CreateIndirectBr(address, indirect->getNumDestinations());
    for (unsigned index = 0; index < indirect->getNumDestinations(); ++index) {
      newBr->addDestination(Blocks.at(indirect->getDestination(index)));
    }
    newBr->copyMetadata(terminator);
    newBr->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *resume = llvm::dyn_cast<llvm::ResumeInst>(&terminator)) {
    llvm::Value *value = resume->getValue();
    llvm::IRBuilder<> builder(newBlock);
    auto *newResume = builder.CreateResume(value);
    newResume->copyMetadata(terminator);
    newResume->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (llvm::isa<llvm::UnreachableInst>(&terminator)) {
    llvm::IRBuilder<> builder(newBlock);
    auto *newUnreachable = builder.CreateUnreachable();
    newUnreachable->copyMetadata(terminator);
    newUnreachable->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  llvm::report_fatal_error("interface materialization: unsupported terminator");
}

void FunctionMaterializer::run() {
  llvm::Function *old = Info.Old;
  llvm::Function *newFunction = Info.New;
  for (size_t index = 0; index < Info.KeptParams.size(); ++index) {
    VMap[old->getArg(Info.KeptParams[index])] =
        newFunction->getArg(index);
  }
  for (const auto &entry : NewFunctions) {
    VMap[entry.first] = entry.second;
  }
  VMap[old] = newFunction;
  unsigned oldIndex = 0;
  for (llvm::BasicBlock &oldBlock : *old) {
    for (llvm::Instruction &instruction : oldBlock) {
      OldOrder[&instruction] = oldIndex++;
    }
  }
  for (llvm::BasicBlock &oldBlock : *old) {
    llvm::BasicBlock *newBlock =
        llvm::BasicBlock::Create(Module.getContext(), oldBlock.getName(),
                                 newFunction);
    Blocks[&oldBlock] = newBlock;
    VMap[&oldBlock] = newBlock;
    if (oldBlock.hasAddressTaken()) {
      VMap[llvm::BlockAddress::get(
          const_cast<llvm::Function *>(old),
          const_cast<llvm::BasicBlock *>(&oldBlock))] =
          llvm::BlockAddress::get(newFunction, newBlock);
    }
  }
  // Pass A：按需克隆指令（LLVM CloneBasicBlock 风格：先保留旧操作数，
  // 最后统一 RemapInstruction）。
  for (llvm::BasicBlock &oldBlock : *old) {
    for (llvm::Instruction &instruction : oldBlock) {
      if (instruction.isTerminator()) {
        continue;
      }
      if (!shouldClone(instruction)) {
        continue;
      }
      materializeValue(&instruction, &oldBlock, nullptr);
    }
  }
  // Pass B：克隆 terminator（包括 ret；ret 的字段来源在 materializeField 里生成）。
  for (llvm::BasicBlock &oldBlock : *old) {
    cloneTerminator(*oldBlock.getTerminator(), oldBlock);
  }
  // Pass C：一次性重映射所有操作数（对应 CloneFunctionBodyInto 的第二遍）。
  materializeMissingOperands();
  remapClonedOperands();
  remapInstructionMetadata();
}

namespace {

llvm::Metadata *remapMetadata(
    llvm::Metadata *md, const llvm::ValueToValueMapTy &valueMap,
    std::map<const llvm::Metadata *, llvm::Metadata *> &cache,
    llvm::SmallPtrSetImpl<const llvm::MDNode *> &active) {
  if (md == nullptr) {
    return nullptr;
  }
  auto cacheIt = cache.find(md);
  if (cacheIt != cache.end()) {
    return cacheIt->second;
  }
  if (auto *valueMd = llvm::dyn_cast<llvm::ValueAsMetadata>(md)) {
    llvm::Value *value = valueMd->getValue();
    auto it = valueMap.find(value);
    if (it != valueMap.end()) {
      llvm::Metadata *result = llvm::ValueAsMetadata::get(it->second);
      cache[md] = result;
      return result;
    }
    if (llvm::isa<llvm::Constant>(value) ||
        llvm::isa<llvm::GlobalValue>(value)) {
      cache[md] = md;
      return md;
    }
    // 死值不再存在于新函数里；用同类型 undef 占位，避免旧函数删除后
    // metadata 里留下悬空引用。
    llvm::Metadata *result = llvm::ValueAsMetadata::get(
        llvm::UndefValue::get(value->getType()));
    cache[md] = result;
    return result;
  }
  auto *tuple = llvm::dyn_cast<llvm::MDTuple>(md);
  if (tuple == nullptr) {
    cache[md] = md;
    return md;
  }
  if (!active.insert(tuple).second) {
    return tuple;
  }
  llvm::SmallVector<llvm::Metadata *, 4> operands;
  bool changed = false;
  for (const llvm::MDOperand &operand : tuple->operands()) {
    llvm::Metadata *mapped =
        remapMetadata(operand.get(), valueMap, cache, active);
    operands.push_back(mapped);
    changed |= mapped != operand.get();
  }
  active.erase(tuple);
  if (!changed) {
    cache[md] = tuple;
    return tuple;
  }
  llvm::MDNode *result =
      tuple->isDistinct()
          ? llvm::MDTuple::getDistinct(tuple->getContext(), operands)
          : llvm::MDTuple::get(tuple->getContext(), operands);
  cache[md] = result;
  return result;
}

} // namespace

void FunctionMaterializer::materializeMissingOperands() {
  // 闭包一般已经覆盖所有 live 操作数；个别情况（例如逐字段按需新出现的
  // 来源）在这里按需补克隆，循环到不动点，然后统一 RemapInstruction。
  bool changed = true;
  while (changed) {
    changed = false;
    for (llvm::BasicBlock &block : *Info.New) {
      for (llvm::Instruction &instruction : block) {
        for (llvm::Value *operand : instruction.operands()) {
          if (auto *argument = llvm::dyn_cast<llvm::Argument>(operand)) {
            if (argument->getParent() == Info.Old &&
                VMap.count(argument) == 0) {
              llvm::report_fatal_error(
                  "interface materialization: live value uses a dropped argument");
            }
          } else if (auto *oldInst =
                         llvm::dyn_cast<llvm::Instruction>(operand)) {
            if (oldInst->getFunction() == Info.Old &&
                VMap.count(oldInst) == 0) {
              llvm::BasicBlock *operandBlock =
                  Blocks.at(oldInst->getParent());
              llvm::Instruction *insertBefore =
                  operandBlock == &block ? &instruction : nullptr;
              materializeValue(oldInst, oldInst->getParent(), insertBefore);
              changed = true;
            }
          } else if (auto *oldBlock =
                         llvm::dyn_cast<llvm::BasicBlock>(operand)) {
            if (oldBlock->getParent() == Info.Old &&
                Blocks.count(oldBlock) == 0) {
              llvm::report_fatal_error(
                  "interface materialization: live value uses an unmapped block");
            }
          }
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&instruction)) {
          for (unsigned index = 0; index < phi->getNumIncomingValues();
               ++index) {
            llvm::BasicBlock *oldBlock = phi->getIncomingBlock(index);
            if (oldBlock->getParent() == Info.Old &&
                Blocks.count(oldBlock) == 0) {
              llvm::report_fatal_error(
                  "interface materialization: phi uses an unmapped block");
            }
          }
        }
      }
    }
  }
}

void FunctionMaterializer::remapClonedOperands() {
  for (llvm::BasicBlock &block : *Info.New) {
    for (llvm::Instruction &instruction : block) {
      llvm::RemapInstruction(&instruction, VMap,
                             llvm::RF_IgnoreMissingLocals);
    }
  }
}

void FunctionMaterializer::remapInstructionMetadata() {
  std::map<const llvm::Metadata *, llvm::Metadata *> cache;
  for (llvm::BasicBlock &block : *Info.New) {
    for (llvm::Instruction &instruction : block) {
      llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>, 4> attachments;
      instruction.getAllMetadata(attachments);
      for (const auto &attachment : attachments) {
        if (attachment.second == nullptr ||
            attachment.first == llvm::LLVMContext::MD_dbg) {
          continue;
        }
        llvm::SmallPtrSet<const llvm::MDNode *, 8> active;
        llvm::Metadata *mapped =
            remapMetadata(attachment.second, VMap, cache, active);
        auto *mappedNode = llvm::dyn_cast_or_null<llvm::MDNode>(mapped);
        if (mappedNode != nullptr && mappedNode != attachment.second) {
          instruction.setMetadata(attachment.first, mappedNode);
        }
      }
    }
  }
}

} // namespace

NativeInterfaceMaterializeSummary materializeNativeInterfaces(
    llvm::Module &module, const NativeInterfacePruningResult &result) {
  NativeInterfaceMaterializeSummary summary;
  // 一致性检查：UsefulValues 里的 extract 不允许指向 dropped 字段，否则闭包
  // 本身矛盾（materializer 会在按需物化时报错）。
  for (const llvm::Value *value : result.UsefulValues) {
    const auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(value);
    if (extract == nullptr || extract->getNumIndices() != 1) {
      continue;
    }
    const auto *call =
        llvm::dyn_cast<llvm::CallBase>(extract->getAggregateOperand());
    if (call == nullptr) {
      continue;
    }
    const llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration()) {
      continue;
    }
    auto droppedIt = result.DroppedReturns.find(callee->getName().str());
    if (droppedIt != result.DroppedReturns.end() &&
        std::find(droppedIt->second.begin(), droppedIt->second.end(),
                  extract->getIndices().front()) != droppedIt->second.end()) {
      llvm::errs() << "closure inconsistency: useful extract of dropped field: "
                   << "callee=" << callee->getName()
                   << " index=" << extract->getIndices().front()
                   << " caller=" << extract->getFunction()->getName()
                   << " extract=" << *extract << "\n";
      llvm::report_fatal_error("closure inconsistency");
    }
  }
  std::vector<MaterializeFunction> functions;
  std::map<llvm::Function *, std::vector<unsigned>> keptParamsOf;
  std::map<llvm::Function *, std::vector<unsigned>> keptReturnsOf;
  std::set<llvm::Function *> prunedVarArgTailsOf;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    const std::string name = function.getName().str();
    if (result.PrunedVarArgTails.count(name) != 0) {
      prunedVarArgTailsOf.insert(&function);
    }
    auto paramsIt = result.KeptParams.find(name);
    auto returnsIt = result.KeptReturns.find(name);
    std::vector<unsigned> keptParams;
    std::vector<unsigned> keptReturns;
    if (paramsIt != result.KeptParams.end()) {
      keptParams = paramsIt->second;
    } else {
      for (unsigned index = 0; index < function.arg_size(); ++index) {
        keptParams.push_back(index);
      }
    }
    if (returnsIt != result.KeptReturns.end()) {
      keptReturns = returnsIt->second;
    } else {
      for (unsigned index = 0; index < returnFieldCount(function); ++index) {
        keptReturns.push_back(index);
      }
    }
    keptParamsOf[&function] = keptParams;
    keptReturnsOf[&function] = keptReturns;
    functions.push_back(MaterializeFunction{&function, nullptr, keptParams,
                                            keptReturns});
  }

  // 建新函数（新签名）。
  std::map<llvm::Function *, llvm::Function *> newFunctions;
  for (MaterializeFunction &info : functions) {
    llvm::Function *old = info.Old;
    llvm::Type *oldReturn = old->getReturnType();
    auto *oldStruct = llvm::dyn_cast<llvm::StructType>(oldReturn);
    llvm::Type *newReturn = oldReturn;
    if (info.KeptReturns.empty()) {
      newReturn = llvm::Type::getVoidTy(module.getContext());
    } else if (info.KeptReturns.size() == 1) {
      newReturn = oldStruct == nullptr
                      ? oldReturn
                      : oldStruct->getElementType(info.KeptReturns.front());
    } else {
      llvm::SmallVector<llvm::Type *, 8> fieldTypes;
      for (unsigned index : info.KeptReturns) {
        fieldTypes.push_back(oldStruct->getElementType(index));
      }
      newReturn =
          llvm::StructType::get(module.getContext(), fieldTypes);
    }
    std::vector<llvm::Type *> paramTypes;
    for (unsigned index : info.KeptParams) {
      paramTypes.push_back(old->getArg(index)->getType());
    }
    auto *newType = llvm::FunctionType::get(newReturn, paramTypes,
                                            old->isVarArg());
    llvm::Function *newFunction = createReplacementFunction(*old, *newType);
    remapRegisterInterfaceMetadata(*old, *newFunction, info.KeptParams,
                                   info.KeptReturns);
    llvm::AttributeList oldAttrs = old->getAttributes();
    llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
    for (unsigned index : info.KeptParams) {
      paramAttrs.push_back(oldAttrs.getParamAttrs(index));
    }
    newFunction->setAttributes(llvm::AttributeList::get(
        module.getContext(), oldAttrs.getFnAttrs(), oldAttrs.getRetAttrs(),
        paramAttrs));
    info.New = newFunction;
    newFunctions[old] = newFunction;
    summary.Functions += 1;
    summary.ParamsRemoved += old->arg_size() - info.KeptParams.size();
    summary.ReturnFieldsRemoved +=
        returnFieldCount(*old) - info.KeptReturns.size();
  }

  // 克隆 body。
  for (MaterializeFunction &info : functions) {
    FunctionMaterializer materializer(module, result, info, newFunctions,
                                      keptParamsOf, keptReturnsOf,
                                      prunedVarArgTailsOf);
    materializer.run();
  }

  // 替换旧函数。
  for (MaterializeFunction &info : functions) {
    info.Old->replaceAllUsesWith(info.New);
    info.Old->eraseFromParent();
  }
  return summary;
}

void printNativeInterfacePruning(const NativeInterfacePruningResult &result,
                                 llvm::raw_ostream &os) {
  const NativeInterfacePruningSummary &summary = result.Summary;
  os << "Native interface pruning: functions=" << summary.Functions
     << " params=" << summary.Params
     << " useful_params=" << summary.UsefulParams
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
