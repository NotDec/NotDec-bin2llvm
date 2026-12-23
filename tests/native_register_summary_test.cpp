#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterSummary.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iostream>
#include <string>

namespace {

llvm::MDNode *registerAccessMetadata(llvm::LLVMContext &context,
                                     const std::string &name) {
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "base=" + name),
      llvm::MDString::get(context, "space=register"),
      llvm::MDString::get(context, "offset=0"),
      llvm::MDString::get(context, "size=8"),
      llvm::MDString::get(context, "name=" + name),
  };
  return llvm::MDNode::get(context, fields);
}

llvm::GlobalVariable *createRegisterGlobal(llvm::Module &module,
                                           const std::string &name) {
  llvm::LLVMContext &context = module.getContext();
  auto *global = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, name);
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "space=register"),
      llvm::MDString::get(context, "offset=0"),
      llvm::MDString::get(context, "size=8"),
      llvm::MDString::get(context, "name=" + name),
  };
  global->setMetadata("notdec.register", llvm::MDNode::get(context, fields));
  return global;
}

void attachTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "RDI";
  abi.Inputs.push_back(std::move(input));

  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);
  output.Storage.Name = "RDX";
  abi.Outputs.push_back(output);

  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "RAX";
  abi.Effects.push_back(killed);
  killed.Storage.Name = "RDX";
  abi.Effects.push_back(killed);

  notdec::bin2llvm::NativeAbiEffect unaffected;
  unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
  unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  unaffected.Storage.Name = "RBX";
  abi.Effects.push_back(unaffected);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// x86-64 传出栈实参测试 ABI：RSP 为栈指针，StackShift=8（callee 侧栈槽
// stack+8 对应 caller 侧 RSP+0）；R9 是普通输入（caller-saved，不在
// Unaffected 中），RBX 为 Unaffected。
void attachX64OutgoingStackTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_x64_outgoing_stack_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "R9";
  abi.Inputs.push_back(input);

  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);

  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "RAX";
  abi.Effects.push_back(killed);

  notdec::bin2llvm::NativeAbiEffect unaffected;
  unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
  unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  unaffected.Storage.Name = "RBX";
  abi.Effects.push_back(unaffected);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

void attachTestFloatOnlyAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_float_only_test";

  notdec::bin2llvm::NativeAbiParamEntry floatOutput;
  floatOutput.MinSize = 1;
  floatOutput.MaxSize = 8;
  floatOutput.MetaType = "float";
  floatOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  floatOutput.Storage.Name = "XMM0_Qa";
  abi.Outputs.push_back(floatOutput);

  notdec::bin2llvm::NativeAbiParamEntry integerOutput;
  integerOutput.MinSize = 1;
  integerOutput.MaxSize = 8;
  integerOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  integerOutput.Storage.Name = "RAX";
  abi.Outputs.push_back(integerOutput);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

void attachExternalEvidenceAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_external_evidence_test";
  for (const char *name : {"RDI", "RSI", "RDX"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name;
    abi.Inputs.push_back(input);
  }

  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);

  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "RAX";
  abi.Effects.push_back(killed);
  killed.Storage.Name = "RDX";
  abi.Effects.push_back(killed);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 已消费尾参测试 ABI：RDI/RSI 是固定参，RDX/RCX 是变参候选寄存器。
void attachConsumedTailAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_consumed_tail_test";
  for (const char *name : {"RDI", "RSI", "RDX", "RCX"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name;
    abi.Inputs.push_back(input);
  }

  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);

  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "RAX";
  abi.Effects.push_back(killed);
  killed.Storage.Name = "RDX";
  abi.Effects.push_back(killed);
  killed.Storage.Name = "RCX";
  abi.Effects.push_back(killed);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// entry-gap 系列测试 ABI：RDX/R8 都是整数输入，R14 是 Unaffected。
void attachEntryGapTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_entry_gap_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  for (const char *name : {"RDI", "RSI", "RDX", "R8"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name;
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);
  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "RAX";
  abi.Effects.push_back(killed);
  for (const char *name : {"RBX", "R14"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

void attachI386StackEvidenceAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_i386_stack_evidence_test";
  abi.StackPointerRegister = "ESP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 4;

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 64;
  input.Align = 4;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Stack;
  input.Storage.Space = "stack";
  input.Storage.Offset = 4;
  abi.Inputs.push_back(input);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

notdec::bin2llvm::NativeRegisterCallInputSlot
registerInputSlot(const std::string &name, unsigned offsetBits = 0,
                  unsigned sizeBits = 64) {
  notdec::bin2llvm::NativeRegisterCallInputSlot slot;
  slot.Kind = notdec::bin2llvm::NativeRegisterCallInputSlotKind::Register;
  slot.UnitName = name;
  slot.OffsetBits = offsetBits;
  slot.SizeBits = sizeBits;
  return slot;
}

notdec::bin2llvm::NativeRegisterCallInputSlot stackInputSlot(uint64_t offset) {
  notdec::bin2llvm::NativeRegisterCallInputSlot slot;
  slot.Kind = notdec::bin2llvm::NativeRegisterCallInputSlotKind::Stack;
  slot.StackSpace = "stack";
  slot.StackOffset = offset;
  slot.StackSize = 4;
  slot.StackAlign = 4;
  slot.SizeBits = 32;
  return slot;
}

llvm::GlobalVariable *createRegisterGlobal(llvm::Module &module,
                                           const std::string &name,
                                           llvm::Type *type, uint64_t offset,
                                           uint64_t size) {
  auto *global = new llvm::GlobalVariable(
      module, type, false, llvm::GlobalValue::ExternalLinkage, nullptr, name);
  llvm::Metadata *fields[] = {
      llvm::MDString::get(module.getContext(), "space=register"),
      llvm::MDString::get(module.getContext(),
                          "offset=" + std::to_string(offset)),
      llvm::MDString::get(module.getContext(), "size=" + std::to_string(size)),
      llvm::MDString::get(module.getContext(), "name=" + name),
  };
  global->setMetadata("notdec.register",
                      llvm::MDNode::get(module.getContext(), fields));
  return global;
}

llvm::StoreInst *storeRegister(llvm::IRBuilder<> &builder,
                               llvm::GlobalVariable *reg, uint64_t value,
                               const std::string &name) {
  llvm::StoreInst *store = builder.CreateStore(
      llvm::ConstantInt::get(reg->getValueType(), value), reg);
  store->setMetadata("notdec.register.access",
                     registerAccessMetadata(reg->getContext(), name));
  return store;
}

llvm::StoreInst *storeRegisterValue(llvm::IRBuilder<> &builder,
                                    llvm::GlobalVariable *reg,
                                    llvm::Value *value,
                                    const std::string &name) {
  llvm::StoreInst *store = builder.CreateStore(value, reg);
  store->setMetadata("notdec.register.access",
                     registerAccessMetadata(reg->getContext(), name));
  return store;
}

llvm::LoadInst *loadRegister(llvm::IRBuilder<> &builder,
                             llvm::GlobalVariable *reg, const std::string &name,
                             const std::string &valueName = "") {
  llvm::LoadInst *load =
      builder.CreateLoad(reg->getValueType(), reg, valueName);
  load->setMetadata("notdec.register.access",
                    registerAccessMetadata(reg->getContext(), name));
  return load;
}

const notdec::bin2llvm::NativeRegisterSummaryFunction *
functionSummary(const notdec::bin2llvm::NativeRegisterSummary &summary,
                const std::string &name) {
  for (const auto &function : summary.Functions) {
    if (function.FunctionName == name) {
      return &function;
    }
  }
  return nullptr;
}

const notdec::bin2llvm::NativeRegisterSummaryRegister *
registerSummary(const notdec::bin2llvm::NativeRegisterSummaryFunction &function,
                const std::string &name) {
  for (const auto &reg : function.Registers) {
    if (reg.Name == name) {
      return &reg;
    }
  }
  return nullptr;
}

const notdec::bin2llvm::NativeRegisterExternalCallsite *
unknownExternalCallsite(const notdec::bin2llvm::NativeRegisterSummary &summary,
                        const std::string &calleeName) {
  for (const auto &callsite : summary.ExternalCallsites) {
    if (callsite.Kind == notdec::bin2llvm::NativeRegisterExternalCallsiteKind::
                             UnknownExternal &&
        callsite.CalleeName == calleeName) {
      return &callsite;
    }
  }
  return nullptr;
}

bool expect(bool condition, const char *message) {
  if (!condition) {
    std::cerr << message << '\n';
    return false;
  }
  return true;
}

bool testKilledReadDoesNotBecomeInput() {
  llvm::LLVMContext context;
  llvm::Module module("summary-killed-read", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "killed_read", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, 7, "RDI");
  (void)loadRegister(builder, rdi, "RDI", "after_kill");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "killed_read");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDI");
  return expect(rdiSummary != nullptr, "missing RDI summary") &&
         expect(!rdiSummary->MayUseEntry,
                "killed RDI read was incorrectly marked MayUseEntry") &&
         expect(rdiSummary->MayBeDefined, "RDI write was not marked modified");
}

bool testPartialWriteDoesNotReadEntryByItself() {
  llvm::LLVMContext context;
  llvm::Module module("summary-partial-write", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "partial_write_rax", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  builder.CreateCall(
      partialWrite,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 7),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "partial_write_rax");
  const auto *raxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RAX");
  auto lower = [](std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return text;
  };
  return expect(raxSummary != nullptr, "missing partial write RAX summary") &&
         expect(!raxSummary->MayUseEntry,
                "partial write helper was incorrectly marked MayUseEntry") &&
         expect(raxSummary->MayBeEntry,
                "partial write did not preserve untouched RAX bits") &&
         expect(raxSummary->MayBeDefined,
                "partial write was not marked as modifying RAX") &&
         expect(lower(raxSummary->MayUseEntryMaskHex) == "",
                "partial write read entry bits") &&
         expect(lower(raxSummary->MayBeEntryMaskHex) == "ffffffff",
                "partial write killed untouched low bits") &&
         expect(lower(raxSummary->MayBeDefinedMaskHex) == "ffffffff00000000",
                "partial write did not mark written high bits");
}

// 部分写覆盖的位，之后即使被读，也不该算"读了入口值"；未覆盖的位仍然
// 是入口读。这是 bit 粒度 effect 相对整寄存器 bool 的关键改进。
bool testPartialWriteBitwiseReadEntry() {
  llvm::LLVMContext context;
  llvm::Module module("summary-partial-write-bitwise-read-entry", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "partial_write_bitwise", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  builder.CreateCall(
      partialWrite,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 7),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  llvm::Value *killed = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)},
      "killed_high");
  builder.CreateStore(killed, sink);
  llvm::Value *kept = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "kept_low");
  builder.CreateStore(kept, sink);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "partial_write_bitwise");
  const auto *raxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RAX");
  std::string readMask =
      raxSummary == nullptr ? "" : raxSummary->MayUseEntryMaskHex;
  std::transform(
      readMask.begin(), readMask.end(), readMask.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  std::string MayBeEntryMask =
      raxSummary == nullptr ? "" : raxSummary->MayBeEntryMaskHex;
  std::transform(
      MayBeEntryMask.begin(), MayBeEntryMask.end(), MayBeEntryMask.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  std::string mayBeDefinedMask =
      raxSummary == nullptr ? "" : raxSummary->MayBeDefinedMaskHex;
  std::transform(
      mayBeDefinedMask.begin(), mayBeDefinedMask.end(), mayBeDefinedMask.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return expect(raxSummary != nullptr, "missing bitwise RAX summary") &&
         expect(readMask == "ffffffff",
                "killed bits were counted as entry reads, kept bits were not") &&
         expect(MayBeEntryMask == "ffffffff",
                "untouched low bits lost entry preservation") &&
         expect(mayBeDefinedMask == "ffffffff00000000",
                "partial write high bits were not marked modified");
}

bool testPartialReadReadsEntry() {
  llvm::LLVMContext context;
  llvm::Module module("summary-partial-read", context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "partial_read_rax", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Value *value = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  builder.CreateStore(value, sink);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "partial_read_rax");
  const auto *raxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RAX");
  std::string entryMask =
      raxSummary == nullptr ? "" : raxSummary->LiveInMaskHex;
  std::transform(
      entryMask.begin(), entryMask.end(), entryMask.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return expect(raxSummary != nullptr, "missing partial read RAX summary") &&
         expect(raxSummary->MayUseEntry,
                "partial read helper was not marked MayUseEntry") &&
         expect(entryMask == "ffffffff",
                "partial read did not keep low 32-bit bits mask") &&
         expect(raxSummary->MayBeEntry,
                "partial read lost entry value preservation") &&
         expect(!raxSummary->MayBeDefined,
                "partial read was incorrectly marked as modifying RAX");
}

bool testKnownVarArgExternalKeepsFullInputBits() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-full-input-bits", context);

  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_vararg_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  for (const char *name : {"RDI", "RSI", "RDX", "RCX"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name;
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);

  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rcx->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  auto *openType = llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *open = llvm::Function::Create(
      openType, llvm::GlobalValue::ExternalLinkage, "open", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "partial_rcx_before_open", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *low = builder.CreateCall(
      partialRead,
      {rcx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  builder.CreateStore(low, sink);
  builder.CreateCall(openType, open);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "partial_rcx_before_open");
  const auto *rcxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RCX");
  std::string entryMask =
      rcxSummary == nullptr ? "" : rcxSummary->LiveInMaskHex;
  std::transform(
      entryMask.begin(), entryMask.end(), entryMask.begin(),
      [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return expect(rcxSummary != nullptr, "missing vararg RCX summary") &&
         expect(rcxSummary->MayUseEntry,
                "known vararg call did not read entry RCX") &&
         expect(entryMask == "ffffffffffffffff",
                "known vararg call did not keep full RCX bits mask");
}

bool testUnknownExternalNoInputsDoesNotReadAbiArguments() {
  llvm::LLVMContext context;
  llvm::Module module("summary-unknown-external-no-inputs", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "unknown_external", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "calls_unknown", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *fn = functionSummary(summary, "calls_unknown");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, rdi->getName().str());
  const auto *rsiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, rsi->getName().str());
  return expect(rdiSummary != nullptr, "missing no-input RDI summary") &&
         expect(rsiSummary != nullptr, "missing no-input RSI summary") &&
         expect(!rdiSummary->MayUseEntry,
                "unknown no-input call read entry RDI") &&
         expect(!rsiSummary->MayUseEntry, "unknown no-input call read entry RSI");
}

bool testKnownExternalShapeReadsOnlyDeclaredRegister() {
  llvm::LLVMContext context;
  llvm::Module module("summary-known-external-shape", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "known_external", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "calls_known", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  notdec::bin2llvm::NativeExternalCallShape shape;
  shape.Inputs.push_back(registerInputSlot("RSI"));
  options.ExternalCallShapes.emplace("known_external", std::move(shape));
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *fn = functionSummary(summary, "calls_known");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, rdi->getName().str());
  const auto *rsiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, rsi->getName().str());
  return expect(rdiSummary != nullptr, "missing known-shape RDI summary") &&
         expect(rsiSummary != nullptr, "missing known-shape RSI summary") &&
         expect(!rdiSummary->MayUseEntry,
                "known external shape read undeclared RDI") &&
         expect(rsiSummary->MayUseEntry,
                "known external shape did not read declared RSI");
}

bool testKnownVarArgUsesFixedThenCallsiteInputs() {
  llvm::LLVMContext context;
  llvm::Module module("summary-known-vararg-callsite-shape", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "known_vararg", module);
  llvm::Function *function =
      llvm::Function::Create(callType, llvm::GlobalValue::ExternalLinkage,
                             "calls_known_vararg", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeExternalCallShape fixedShape;
  fixedShape.Inputs.push_back(registerInputSlot("RDI"));
  fixedShape.VarArgInputs.push_back(registerInputSlot("RSI"));
  fixedShape.VarArgInputs.push_back(registerInputSlot("RDX"));
  fixedShape.FixedArgs = 1;
  fixedShape.VarArg = true;

  notdec::bin2llvm::NativeRegisterSummaryOptions baseOptions;
  baseOptions.AttachMetadata = false;
  baseOptions.ExternalCallShapes.emplace("known_vararg", fixedShape);
  baseOptions.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  baseOptions.CollectExternalCallsiteEvidence = true;
  auto baseSummary =
      notdec::bin2llvm::runNativeRegisterSummary(module, baseOptions);
  const auto *baseFn = functionSummary(baseSummary, "calls_known_vararg");
  const auto *baseRdi = baseFn == nullptr
                            ? nullptr
                            : registerSummary(*baseFn, rdi->getName().str());
  const auto *baseRsi = baseFn == nullptr
                            ? nullptr
                            : registerSummary(*baseFn, rsi->getName().str());

  const notdec::bin2llvm::NativeRegisterExternalCallsite *evidence = nullptr;
  for (const auto &candidate : baseSummary.ExternalCallsites) {
    if (candidate.Call == call &&
        candidate.Kind ==
            notdec::bin2llvm::NativeRegisterExternalCallsiteKind::KnownVarArg) {
      evidence = &candidate;
    }
  }
  if (!expect(baseRdi != nullptr && baseRdi->MayUseEntry,
              "known vararg base summary did not read fixed RDI") ||
      !expect(baseRsi != nullptr && !baseRsi->MayUseEntry,
              "known vararg base summary read RSI tail") ||
      !expect(evidence != nullptr && evidence->Slots.size() == 2,
              "known vararg base summary did not collect tail evidence")) {
    return false;
  }

  notdec::bin2llvm::NativeExternalCallShape callsiteShape = fixedShape;
  callsiteShape.Inputs.push_back(registerInputSlot("RSI"));
  notdec::bin2llvm::NativeRegisterSummaryOptions finalOptions = baseOptions;
  finalOptions.CollectExternalCallsiteEvidence = false;
  finalOptions.ExternalCallsiteShapes.emplace(call, std::move(callsiteShape));
  auto finalSummary =
      notdec::bin2llvm::runNativeRegisterSummary(module, finalOptions);
  const auto *finalFn = functionSummary(finalSummary, "calls_known_vararg");
  const auto *finalRsi = finalFn == nullptr
                             ? nullptr
                             : registerSummary(*finalFn, rsi->getName().str());
  const auto *finalRdx = finalFn == nullptr
                             ? nullptr
                             : registerSummary(*finalFn, rdx->getName().str());
  return expect(finalRsi != nullptr && finalRsi->MayUseEntry,
                "known vararg final summary did not read inferred RSI") &&
         expect(finalRdx != nullptr && !finalRdx->MayUseEntry,
                "known vararg final summary read uninferred RDX");
}

bool testUnknownExternalCallsiteEvidenceClassifiesOrigins() {
  llvm::LLVMContext context;
  llvm::Module module("summary-unknown-external-evidence", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDX");

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *producer = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "unknown_producer", module);
  llvm::Function *target = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "unknown_target", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "evidence_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(callType, producer);
  llvm::LoadInst *produced = loadRegister(builder, rax, "RAX", "produced");
  storeRegisterValue(builder, rsi, produced, "RSI");
  storeRegister(builder, rdi, 7, "RDI");
  builder.CreateCall(callType, target);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  options.ExternalEvidenceSlots = {
      registerInputSlot("RDI"),
      registerInputSlot("RSI"),
      registerInputSlot("RDX"),
  };
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *callsite = unknownExternalCallsite(summary, "unknown_target");
  if (!expect(callsite != nullptr, "missing unknown target evidence") ||
      !expect(callsite->Slots.size() == 3,
              "unknown target evidence slot count mismatch")) {
    return false;
  }
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(callsite->Slots[0].Origin == Origin::LocalDefinition,
                "RDI evidence was not classified as local") &&
         expect(callsite->Slots[1].Origin == Origin::LocalDefinition,
                "RSI explicit write from a call value was not local") &&
         expect(callsite->Slots[2].Origin == Origin::CallClobber,
                "RDX evidence was not classified as call clobber");
}

bool testI386AlignedStackCallsiteEvidenceUsesCurrentEsp() {
  llvm::LLVMContext context;
  llvm::Module module("summary-i386-aligned-stack-evidence", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackEvidenceAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp = createRegisterGlobal(module, "ESP", i32, 0, 4);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external =
      llvm::Function::Create(callType, llvm::GlobalValue::ExternalLinkage,
                             "unknown_stack_target", module);
  llvm::Function *function =
      llvm::Function::Create(callType, llvm::GlobalValue::ExternalLinkage,
                             "aligned_stack_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryEsp = loadRegister(builder, esp, "ESP", "entry.esp");
  llvm::Value *alignedEsp = builder.CreateAnd(
      entryEsp, llvm::ConstantInt::get(i32, -16, true), "esp.aligned");
  storeRegisterValue(builder, esp, alignedEsp, "ESP");
  llvm::Value *argPointer =
      builder.CreateIntToPtr(alignedEsp, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(i32, 55), argPointer);
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.IgnoredRegisters.insert("ESP");
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  options.ExternalEvidenceSlots = {stackInputSlot(4)};
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *callsite =
      unknownExternalCallsite(summary, "unknown_stack_target");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(callsite != nullptr,
                "missing aligned i386 stack callsite evidence") &&
         expect(callsite->Slots.size() == 1,
                "aligned i386 stack evidence slot count mismatch") &&
         expect(callsite->Slots[0].Origin == Origin::LocalDefinition,
                "aligned i386 stack store was not matched at current ESP");
}

bool testI386TailStackCallsiteEvidenceKeepsCalleeOffset() {
  llvm::LLVMContext context;
  llvm::Module module("summary-i386-tail-stack-evidence", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackEvidenceAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp = createRegisterGlobal(module, "ESP", i32, 0, 4);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "unknown_tail_target",
      module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "tail_stack_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryEsp = loadRegister(builder, esp, "ESP", "entry.esp");
  llvm::Value *argAddress =
      builder.CreateAdd(entryEsp, llvm::ConstantInt::get(i32, 4), "arg.addr");
  llvm::Value *argPointer =
      builder.CreateIntToPtr(argAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(i32, 55), argPointer);
  // SummarySSA can leave the restored tail-call SP in a relative coordinate.
  // The outgoing slot is still anchored on the entry stack pointer.
  llvm::Value *relativeEsp = builder.CreateAnd(
      entryEsp, llvm::ConstantInt::get(i32, -16, true), "esp.relative");
  storeRegisterValue(builder, esp, relativeEsp, "ESP");
  llvm::CallInst *call = builder.CreateCall(callType, external);
  call->setTailCallKind(llvm::CallInst::TCK_Tail);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.IgnoredRegisters.insert("ESP");
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  options.ExternalEvidenceSlots = {stackInputSlot(4)};
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *callsite =
      unknownExternalCallsite(summary, "unknown_tail_target");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(callsite != nullptr, "missing i386 tail stack evidence") &&
         expect(callsite->Slots.size() == 1,
                "i386 tail stack evidence slot count mismatch") &&
         expect(callsite->Slots[0].Origin == Origin::LocalDefinition,
                "i386 tail stack store lost the callee-entry offset");
}

bool testI386RewrittenFrameStackEvidenceMatchesAllocaSlot() {
  llvm::LLVMContext context;
  llvm::Module module("summary-i386-rewritten-frame-evidence", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackEvidenceAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp = createRegisterGlobal(module, "ESP", i32, 0, 4);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external =
      llvm::Function::Create(callType, llvm::GlobalValue::ExternalLinkage,
                             "unknown_stack_target", module);
  llvm::Function *function =
      llvm::Function::Create(callType, llvm::GlobalValue::ExternalLinkage,
                             "rewritten_frame_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  // Mimic a rewritten native frame: alloca size is exactly -frameLow, and the
  // outgoing argument store lives at allocaOffset = entryOffset - frameLow.
  auto *frameType = llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 8);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
  // entryOffset -4 -> allocaOffset 4 (frameLow == -8).
  llvm::Value *slot =
      builder.CreateInBoundsGEP(llvm::Type::getInt8Ty(context), frame,
                                llvm::ConstantInt::get(i32, 4));
  builder.CreateStore(llvm::ConstantInt::get(i32, 55), slot);
  llvm::LoadInst *entryEsp = loadRegister(builder, esp, "ESP", "entry.esp");
  llvm::Value *pushed =
      builder.CreateSub(entryEsp, llvm::ConstantInt::get(i32, 4));
  storeRegisterValue(builder, esp, pushed, "ESP");
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.IgnoredRegisters.insert("ESP");
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  options.ExternalEvidenceSlots = {stackInputSlot(4)};
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *callsite =
      unknownExternalCallsite(summary, "unknown_stack_target");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(callsite != nullptr,
                "missing rewritten frame stack callsite evidence") &&
         expect(callsite->Slots.size() == 1,
                "rewritten frame stack evidence slot count mismatch") &&
         expect(callsite->Slots[0].Origin == Origin::LocalDefinition,
                "rewritten frame outgoing store was not matched via alloca");
}

bool testCalleeReadPropagatesToCallerEntry() {
  llvm::LLVMContext context;
  llvm::Module module("summary-call-read", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "reads_rdi", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::LoadInst *arg = loadRegister(calleeBuilder, rdi, "RDI", "arg");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  calleeBuilder.CreateStore(arg, sink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "caller_entry_forwards_rdi", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(type, callee);
  callerBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "caller_entry_forwards_rdi");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDI");
  return expect(rdiSummary != nullptr, "missing caller RDI summary") &&
         expect(rdiSummary->MayUseEntry,
                "callee MayUseEntry did not propagate to caller entry RDI");
}

bool testSparseJoinKeepsUntouchedPath() {
  llvm::LLVMContext context;
  llvm::Module module("summary-sparse-join", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "branch_write_then_read", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *writeBlock =
      llvm::BasicBlock::Create(context, "write", function);
  llvm::BasicBlock *keepBlock =
      llvm::BasicBlock::Create(context, "keep", function);
  llvm::BasicBlock *joinBlock =
      llvm::BasicBlock::Create(context, "join", function);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(llvm::ConstantInt::getTrue(context), writeBlock,
                       keepBlock);
  builder.SetInsertPoint(writeBlock);
  storeRegister(builder, rdi, 7, "RDI");
  builder.CreateBr(joinBlock);
  builder.SetInsertPoint(keepBlock);
  builder.CreateBr(joinBlock);
  builder.SetInsertPoint(joinBlock);
  (void)loadRegister(builder, rdi, "RDI", "maybe_entry");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "branch_write_then_read");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDI");
  return expect(rdiSummary != nullptr, "missing branch RDI summary") &&
         expect(rdiSummary->MayUseEntry,
                "sparse join lost untouched path before read") &&
         expect(rdiSummary->MayBeEntry,
                "sparse join lost MayBeEntry from untouched path") &&
         expect(rdiSummary->MayBeDefined,
                "sparse join lost MayBeDefined from write path");
}

bool testTopDownLivenessKeepsOnlyUsedReturn() {
  llvm::LLVMContext context;
  llvm::Module module("summary-live-return", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "writes_rax_rdx", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  storeRegister(calleeBuilder, rax, 1, "RAX");
  storeRegister(calleeBuilder, rdx, 2, "RDX");
  calleeBuilder.CreateRetVoid();

  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "uses_only_rax", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(calleeType, callee);
  llvm::LoadInst *loaded = loadRegister(callerBuilder, rax, "RAX", "ret_rax");
  callerBuilder.CreateRet(loaded);

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "writes_rax_rdx");
  const auto *raxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RAX");
  const auto *rdxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDX");
  return expect(raxSummary != nullptr, "missing callee RAX summary") &&
         expect(rdxSummary != nullptr, "missing callee RDX summary") &&
         expect(raxSummary->MayBeDefined, "RAX write was not marked modified") &&
         expect(rdxSummary->MayBeDefined, "RDX write was not marked modified") &&
         expect(raxSummary->LiveOut,
                "used RAX return was not marked as a live return") &&
         expect(!rdxSummary->LiveOut,
                "unused RDX return was incorrectly marked as a live return");
}

bool testRootLivenessSkipsFloatOnlyAbiOutput() {
  llvm::LLVMContext context;
  llvm::Module module("summary-root-liveness-skips-float-output", context);
  attachTestFloatOnlyAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zmm0 = createRegisterGlobal(
      module, "ZMM0", llvm::IntegerType::get(context, 512), 4608, 64);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "root_writes_rax_zmm0", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rax, 1, "RAX");
  builder.CreateStore(llvm::ConstantInt::get(zmm0->getValueType(), 2), zmm0);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "root_writes_rax_zmm0");
  const auto *raxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RAX");
  const auto *zmmSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "ZMM0");
  return expect(raxSummary != nullptr, "missing root RAX summary") &&
         expect(zmmSummary != nullptr, "missing root ZMM0 summary") &&
         expect(raxSummary->LiveOut,
                "root integer ABI return was not live") &&
         expect(!zmmSummary->LiveOut,
                "root float ABI output was incorrectly live");
}

bool testSavedRegisterRestoreIsPreserved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-saved-register-restore", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "save_clobber_restore_rbx", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::LoadInst *rbxEntry = loadRegister(builder, rbx, "RBX", "rbx.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(rbxEntry, slot);
  storeRegister(builder, rbx, 42, "RBX");
  llvm::LoadInst *saved = builder.CreateLoad(rbx->getValueType(), slot);
  storeRegisterValue(builder, rbx, saved, "RBX");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "save_clobber_restore_rbx");
  const auto *rbxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RBX");
  return expect(rbxSummary != nullptr, "missing RBX summary") &&
         expect(rbxSummary->MayBeEntry, "restored RBX lost entry value") &&
         expect(!rbxSummary->MayBeDefined,
                "restored RBX was still marked modified");
}

bool testOverwrittenSavedRegisterSlotIsNotPreserved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-saved-register-overwritten", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "overwrite_saved_rbx_slot", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::LoadInst *rbxEntry = loadRegister(builder, rbx, "RBX", "rbx.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(rbxEntry, slot);
  builder.CreateStore(llvm::ConstantInt::get(rbx->getValueType(), 7), slot);
  storeRegister(builder, rbx, 42, "RBX");
  llvm::LoadInst *saved = builder.CreateLoad(rbx->getValueType(), slot);
  storeRegisterValue(builder, rbx, saved, "RBX");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "overwrite_saved_rbx_slot");
  const auto *rbxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RBX");
  return expect(rbxSummary != nullptr, "missing overwritten RBX summary") &&
         expect(rbxSummary->MayBeDefined,
                "overwritten saved RBX slot was incorrectly preserved");
}

// 造一个"push 只用于栈对齐"的函数：把入口 RCX 存进 rsp-8，调用一次，再把槽
// 里的值 pop 进另一个寄存器（RAX）。LLVM 源码里这种 push 的寄存器是 undef、
// pop 目标是 findDeadCallerSavedReg 挑的死寄存器；GCC 的 push %rcx + pop %rax
// 同理。入口 RCX 不该被当成真实使用。
struct StackAdjustFixture {
  llvm::GlobalVariable *Rsp = nullptr;
  llvm::GlobalVariable *Rcx = nullptr;
  llvm::GlobalVariable *Rax = nullptr;
  llvm::Value *Slot = nullptr;
  llvm::LoadInst *RcxEntry = nullptr;
  llvm::LoadInst *RspEntry = nullptr;
};

StackAdjustFixture buildStackAdjustPrologue(llvm::Module &module,
                                            llvm::LLVMContext &context,
                                            llvm::IRBuilder<> &builder,
                                            llvm::Function *function) {
  StackAdjustFixture fixture;
  fixture.Rsp = createRegisterGlobal(module, "RSP");
  fixture.Rcx = createRegisterGlobal(module, "RCX");
  fixture.Rax = createRegisterGlobal(module, "RAX");
  fixture.RspEntry =
      loadRegister(builder, fixture.Rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      fixture.RspEntry,
      llvm::ConstantInt::get(fixture.Rsp->getValueType(), -8, true));
  fixture.Slot = builder.CreateIntToPtr(
      slotAddress, llvm::PointerType::get(context, 0));
  fixture.RcxEntry =
      loadRegister(builder, fixture.Rcx, "RCX", "rcx.entry");
  builder.CreateStore(fixture.RcxEntry, fixture.Slot);
  return fixture;
}

bool testStackAdjustmentPushIsNotEntryRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-stack-adjust-push", context);
  attachTestAbi(module);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "stack_adjust_ext", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "stack_adjust_push_rcx",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  StackAdjustFixture fixture =
      buildStackAdjustPrologue(module, context, builder, function);
  builder.CreateCall(voidType, external);
  llvm::LoadInst *saved =
      builder.CreateLoad(fixture.Rcx->getValueType(), fixture.Slot);
  storeRegisterValue(builder, fixture.Rax, saved, "RAX");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "stack_adjust_push_rcx");
  const auto *rcxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RCX");
  const auto *raxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RAX");
  return expect(rcxSummary != nullptr, "missing RCX summary") &&
         expect(!rcxSummary->MayUseEntry,
                "stack alignment push made the scratch register an input") &&
         expect(raxSummary != nullptr && raxSummary->MayBeDefined,
                "dead pop target was not recorded as a write");
}

bool testCallerSavedSaveRestoreIsEntryRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-caller-saved-restore", context);
  attachTestAbi(module);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "caller_saved_ext", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "caller_saved_save_rcx",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  StackAdjustFixture fixture =
      buildStackAdjustPrologue(module, context, builder, function);
  builder.CreateCall(voidType, external);
  llvm::LoadInst *saved =
      builder.CreateLoad(fixture.Rcx->getValueType(), fixture.Slot);
  storeRegisterValue(builder, fixture.Rcx, saved, "RCX");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "caller_saved_save_rcx");
  const auto *rcxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RCX");
  return expect(rcxSummary != nullptr, "missing RCX summary after restore") &&
         expect(rcxSummary->MayUseEntry,
                "real caller-saved save/restore lost the entry read");
}

bool testStackAdjustmentPopUseKeepsEntryRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-stack-adjust-pop-used", context);
  attachTestAbi(module);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "pop_used_ext", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "stack_adjust_pop_used",
      module);
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "stack_adjust_sink");
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  StackAdjustFixture fixture =
      buildStackAdjustPrologue(module, context, builder, function);
  builder.CreateCall(voidType, external);
  llvm::LoadInst *saved =
      builder.CreateLoad(fixture.Rcx->getValueType(), fixture.Slot);
  storeRegisterValue(builder, fixture.Rax, saved, "RAX");
  llvm::LoadInst *use = loadRegister(builder, fixture.Rax, "RAX", "rax.use");
  builder.CreateStore(use, sink);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "stack_adjust_pop_used");
  const auto *rcxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RCX");
  return expect(rcxSummary != nullptr, "missing RCX summary after used pop") &&
         expect(rcxSummary->MayUseEntry,
                "pop value that is read afterwards was treated as padding");
}

bool testImplicitCalleeSavedRestoreIsPreserved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-implicit-callee-saved-restore", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "implicit_restore_rbx", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::LoadInst *rbxEntry = loadRegister(builder, rbx, "RBX", "rbx.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(rbxEntry, slot);
  storeRegister(builder, rbx, 42, "RBX");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "implicit_restore_rbx");
  const auto *rbxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RBX");
  return expect(rbxSummary != nullptr, "missing implicit RBX summary") &&
         expect(rbxSummary->MayBeEntry,
                "implicit restored RBX lost entry value") &&
         expect(!rbxSummary->MayBeDefined,
                "implicit restored RBX was still marked modified");
}

} // namespace


const notdec::bin2llvm::NativeRegisterLivenessOriginReport *
livenessOriginReport(const notdec::bin2llvm::NativeRegisterSummary &summary,
                   const std::string &registerName) {
  for (const auto &report : summary.LivenessOrigins) {
    if (report.RegisterName == registerName) {
      return &report;
    }
  }
  return nullptr;
}

bool hasOriginSource(
    const notdec::bin2llvm::NativeRegisterLivenessOriginReport &report,
    const std::string &fnName) {
  for (const auto &src : report.Sources) {
    if (src.FunctionName == fnName) {
      return true;
    }
  }
  return false;
}

bool testLivenessOriginCalleeMayUseEntryThroughCaller() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-callee-read-entry", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *clobberer = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "clobberer", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", clobberer));
    storeRegister(b, r10, 7, "R10");
    b.CreateRetVoid();
  }

  llvm::Function *reader = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "reader", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", reader));
    llvm::Value *v = loadRegister(b, r10, "R10", "r10_in");
    storeRegisterValue(b, rax, v, "RAX");
    b.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "caller", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", caller));
    b.CreateCall(clobberer);
    b.CreateCall(reader);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *r10Report = livenessOriginReport(summary, "R10");
  if (!expect(r10Report != nullptr, "missing R10 liveness origin report")) {
    return false;
  }
  return expect(r10Report->Sources.size() == 1,
                "expected exactly 1 R10 source") &&
         expect(r10Report->Sources[0].FunctionName == "reader",
                "expected reader to be the R10 source, not caller") &&
         expect(r10Report->Sources[0].LocalRead,
                "expected reader source to be LocalRead") &&
         expect(r10Report->PassThrough == 1,
                "expected caller to be counted as pass_through") &&
         expect(r10Report->UnexplainedSources.empty(),
                "expected no unexplained sources for R10");
}

bool testLivenessOriginCycleFindsLocalReader() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-cycle", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *fnA = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "fnA", module);
  llvm::Function *fnB = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "fnB", module);

  {
    auto *entry = llvm::BasicBlock::Create(context, "entry", fnA);
    auto *rec = llvm::BasicBlock::Create(context, "rec", fnA);
    auto *exit = llvm::BasicBlock::Create(context, "exit", fnA);
    llvm::IRBuilder<> b(entry);
    llvm::Value *cond =
        b.CreateICmpNE(loadRegister(b, rax, "RAX"), b.getInt64(0));
    b.CreateCondBr(cond, rec, exit);
    b.SetInsertPoint(rec);
    b.CreateCall(fnB);
    llvm::Value *v = loadRegister(b, r10, "R10", "r10_after_b");
    storeRegisterValue(b, rax, v, "RAX");
    b.CreateBr(exit);
    b.SetInsertPoint(exit);
    storeRegister(b, r10, 1, "R10");
    b.CreateRetVoid();
  }

  {
    auto *entry = llvm::BasicBlock::Create(context, "entry", fnB);
    llvm::IRBuilder<> b(entry);
    b.CreateCall(fnA);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *r10Report = livenessOriginReport(summary, "R10");
  if (!expect(r10Report != nullptr, "missing R10 report in cycle test")) {
    return false;
  }
  return expect(hasOriginSource(*r10Report, "fnA"),
                "expected fnA to be detected as source even inside cycle") &&
         expect(!hasOriginSource(*r10Report, "fnB"),
                "expected fnB not to be reported as source") &&
         expect(r10Report->PassThrough == 1,
                "expected fnB to be pass_through") &&
         expect(r10Report->UnexplainedSources.empty(),
                "expected no unexplained sources in cycle test");
}

bool testLivenessOriginKilledCalleeMayUseEntryNotAdded() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-killed-read", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *clobberer = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "clobberer", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", clobberer));
    storeRegister(b, rdi, 9, "RDI");
    b.CreateRetVoid();
  }

  llvm::Function *normalArgCallee = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "normal_arg_callee",
      module);
  {
    llvm::IRBuilder<> b(
        llvm::BasicBlock::Create(context, "entry", normalArgCallee));
    llvm::Value *v = loadRegister(b, rdi, "RDI");
    storeRegisterValue(b, rax, v, "RAX");
    b.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "caller", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", caller));
    b.CreateCall(clobberer);
    llvm::Value *v = loadRegister(b, rdi, "RDI");
    storeRegisterValue(b, rax, v, "RAX");
    storeRegister(b, rdi, 42, "RDI");
    b.CreateCall(normalArgCallee);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *rdiReport = livenessOriginReport(summary, "RDI");
  if (!expect(rdiReport != nullptr, "missing RDI report in killed-read test")) {
    return false;
  }
  return expect(hasOriginSource(*rdiReport, "caller"),
                "expected caller to be local_read source") &&
         expect(!hasOriginSource(*rdiReport, "normal_arg_callee"),
                "killed callee MayUseEntry should not be pulled into liveness graph") &&
         expect(rdiReport->UnexplainedSources.empty(),
                "expected no unexplained sources in killed-read test");
}

bool testLivenessOriginExternalArgSource() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-external-arg", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *extFn = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "ext_fn", module);
  llvm::Function *clobberer = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "clobberer", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", clobberer));
    storeRegister(b, rdi, 3, "RDI");
    b.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "caller", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", caller));
    b.CreateCall(clobberer);
    b.CreateCall(extFn);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.ExternalCallShapes["ext_fn"].Inputs.push_back(
      registerInputSlot("RDI"));
  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *rdiReport = livenessOriginReport(summary, "RDI");
  if (!expect(rdiReport != nullptr, "missing RDI report in external-arg test")) {
    return false;
  }
  return expect(rdiReport->Sources.size() == 1 &&
                    rdiReport->Sources[0].FunctionName == "caller" &&
                    rdiReport->Sources[0].ExternalArg,
                "expected caller to be ExternalArg source") &&
         expect(rdiReport->UnexplainedSources.empty(),
                "expected no unexplained sources in external-arg test");
}

// 效应定点必须从 identity（⊥）起步：自递归函数里对"还没算出来的自己"的调用
// 不能按未知外部调用（全 clobber）处理，否则 untouched 寄存器会凭空变成
// MayBeDefined，hexx64 上就是返回值/入口形参/寄存器读的整条透传链。
bool testSelfRecursionPreservesUntouchedRegister() {
  llvm::LLVMContext context;
  llvm::Module module("summary-self-recursion-preserves", context);
  attachTestAbi(module);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)r10;
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *rec = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "self_rec", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", rec));
    b.CreateCall(rec);
    b.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "self_rec");
  const auto *r10Summary =
      fn == nullptr ? nullptr : registerSummary(*fn, "R10");
  return expect(r10Summary != nullptr, "missing R10 summary") &&
         expect(!r10Summary->MayBeDefined,
                "self-recursive function spuriously clobbers an untouched "
                "register") &&
         expect(r10Summary->MayBeEntry,
                "self-recursive function should preserve an untouched "
                "register");
}

// 从 identity 起步的迭代必须能把真实写补上：互递归里另一方写 R10，
// 本函数最终也要标 MayBeDefined，不能因为第一轮"对方什么都没做"就漏掉。
bool testMutualRecursionStillFindsRealWrite() {
  llvm::LLVMContext context;
  llvm::Module module("summary-mutual-recursion-write", context);
  attachTestAbi(module);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *first = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "first", module);
  llvm::Function *second = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "second", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", first));
    b.CreateCall(second);
    b.CreateRetVoid();
  }
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", second));
    b.CreateCall(first);
    b.CreateStore(llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7),
                  r10);
    b.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *firstFn = functionSummary(summary, "first");
  const auto *firstR10 =
      firstFn == nullptr ? nullptr : registerSummary(*firstFn, "R10");
  return expect(firstR10 != nullptr, "missing first/R10 summary") &&
         expect(firstR10->MayBeDefined,
                "mutual recursion lost the real R10 write");
}

// 正例 1：内部 vararg callee 的变参尾不在其固定 MayUseEntry 里，调用
// 前 RDX spill→reload→R8 不能被误判为栈对齐 padding，MayUseEntry(RDX)
// 必须保留全 64 位。
bool testInternalVarArgSpillNotTreatedAsStackPadding() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-spill", context);
  attachEntryGapTestAbi(module);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  auto *varArgFnTy =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true);

  llvm::Function *callee = llvm::Function::Create(
      varArgFnTy, llvm::GlobalValue::InternalLinkage,
      "internal_vararg_callee", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", callee));
    b.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "vararg_spill_caller",
      module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *rdxValue = loadRegister(b, rdx, "RDX", "rdx.entry");
    llvm::Value *rspValue = loadRegister(b, rsp, "RSP", "rsp.entry");
    llvm::Value *slotAddress = b.CreateAdd(
        rspValue,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), -8, true));
    llvm::Value *slot = b.CreateIntToPtr(
        slotAddress, llvm::PointerType::getUnqual(context));
    b.CreateStore(rdxValue, slot);
    llvm::Value *reloaded =
        b.CreateLoad(llvm::Type::getInt64Ty(context), slot, "rdx.reload");
    storeRegisterValue(b, r8, reloaded, "R8");
    b.CreateCall(varArgFnTy, callee);
    b.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "vararg_spill_caller");
  const auto *rdxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDX");
  std::string rdxMask =
      rdxSummary == nullptr ? "" : rdxSummary->MayUseEntryMaskHex;
  std::transform(rdxMask.begin(), rdxMask.end(), rdxMask.begin(),
                 [](unsigned char ch) {
                   return static_cast<char>(std::tolower(ch));
                 });
  return expect(rdxSummary != nullptr, "missing vararg_spill_caller/RDX summary") &&
         expect(rdxSummary->MayUseEntry,
                "internal vararg call made the RDX spill look like stack padding") &&
         expect(rdxMask == "ffffffffffffffff",
                "internal vararg spill lost the full-width RDX entry read");
}

// 正例 2：callee 对 Abi.Unaffected 的 R14 有 MayUseEntry，caller 调用
// 前未写 R14。applyFunctionEffect 必须传播 MayUseEntry，同时保持
// MayBeDefined=0、MayBeEntry 全 1（不破坏 callee-saved 保留性）。
bool testUnaffectedCalleeMayUseEntryPropagatesToCaller() {
  llvm::LLVMContext context;
  llvm::Module module("summary-unaffected-propagate", context);
  attachEntryGapTestAbi(module);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *callee = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "unaffected_reader",
      module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *v = loadRegister(b, r14, "R14", "r14_in");
    storeRegisterValue(b, rax, v, "RAX");
    b.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "unaffected_caller",
      module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", caller));
    b.CreateCall(callee);
    b.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "unaffected_caller");
  const auto *r14Summary =
      fn == nullptr ? nullptr : registerSummary(*fn, "R14");
  auto lowerMask = [](const std::string &text) {
    std::string lowered = text;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char ch) {
                     return static_cast<char>(std::tolower(ch));
                   });
    return lowered;
  };
  return expect(r14Summary != nullptr, "missing unaffected_caller/R14 summary") &&
         expect(r14Summary->MayUseEntry,
                "Unaffected callee MayUseEntry did not propagate to caller") &&
         expect(!r14Summary->MayBeDefined,
                "Unaffected propagation invented a caller R14 definition") &&
         expect(r14Summary->MayBeEntry,
                "Unaffected propagation destroyed caller R14 entry value") &&
         expect(lowerMask(r14Summary->MayUseEntryMaskHex) ==
                    "ffffffffffffffff",
                "Unaffected propagation did not carry full-width MayUseEntry") &&
         expect(lowerMask(r14Summary->MayBeEntryMaskHex) ==
                    "ffffffffffffffff",
                "Unaffected propagation shrank MayBeEntry mask") &&
         expect(lowerMask(r14Summary->MayBeDefinedMaskHex).empty(),
                "Unaffected propagation invented a MayBeDefined mask");
}

// SCC 首轮里同 SCC callee 的 Effects 只是 identity 下界，不能据此判定
// "调用不读 RSI"。否则 fnA 里保存 RDI 的普通 spill 槽会被 registerValueDiesAfter
// 误判成栈对齐 padding 并被 StackAdjustmentSlots 永久缓存，RDI 入口读丢失。
bool testMutualRecursionSpillNotTreatedAsStackPadding() {
  llvm::LLVMContext context;
  llvm::Module module("summary-mutual-recursion-spill", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "mutual_spill_sink");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *fnA = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "mutual_spill_a", module);
  llvm::Function *fnB = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "mutual_spill_b", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", fnA));
    llvm::Value *rdiValue = loadRegister(b, rdi, "RDI", "rdi.entry");
    llvm::Value *rspValue = loadRegister(b, rsp, "RSP", "rsp.entry");
    llvm::Value *slotAddress = b.CreateAdd(
        rspValue, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), -8,
                                         true));
    llvm::Value *slot = b.CreateIntToPtr(
        slotAddress, llvm::PointerType::getUnqual(context));
    b.CreateStore(rdiValue, slot);
    llvm::Value *reloaded =
        b.CreateLoad(llvm::Type::getInt64Ty(context), slot, "rdi.reload");
    storeRegisterValue(b, rsi, reloaded, "RSI");
    b.CreateCall(voidFnTy, fnB);
    b.CreateRetVoid();
  }
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", fnB));
    llvm::Value *rsiValue = loadRegister(b, rsi, "RSI", "rsi.entry");
    b.CreateStore(rsiValue, sink);
    b.CreateCall(voidFnTy, fnA);
    b.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "mutual_spill_a");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDI");
  return expect(rdiSummary != nullptr, "missing mutual_spill_a/RDI summary") &&
         expect(rdiSummary->MayUseEntry,
                "mutual-recursion spill was treated as stack padding and lost "
                "the RDI entry read");
}

bool testLivenessOriginSelfRecursionEntryRead() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-self-recursion", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *clobberer = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "clobberer", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", clobberer));
    storeRegister(b, r8, 5, "R8");
    b.CreateRetVoid();
  }

  llvm::Function *rec = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "self_rec", module);
  {
    auto *entry = llvm::BasicBlock::Create(context, "entry", rec);
    auto *go = llvm::BasicBlock::Create(context, "go", rec);
    auto *done = llvm::BasicBlock::Create(context, "done", rec);
    llvm::IRBuilder<> b(entry);
    llvm::Value *v = loadRegister(b, r8, "R8");
    storeRegisterValue(b, rax, v, "RAX");
    llvm::Value *cond = b.CreateICmpNE(v, b.getInt64(0));
    b.CreateCondBr(cond, go, done);
    b.SetInsertPoint(go);
    b.CreateCall(clobberer);
    b.CreateCall(rec);
    b.CreateBr(done);
    b.SetInsertPoint(done);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *r8Report = livenessOriginReport(summary, "R8");
  if (!expect(r8Report != nullptr, "missing R8 report in self-recursion test")) {
    return false;
  }
  return expect(r8Report->Sources.size() == 1 &&
                    r8Report->Sources[0].FunctionName == "self_rec" &&
                    r8Report->Sources[0].LocalRead,
                "expected self_rec to be LocalRead source") &&
         expect(r8Report->UnexplainedSources.empty(),
                "expected no unexplained sources in self-recursion test");
}

bool testLivenessOriginSiteAttribution() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-site-attribution", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *clobberer = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "clobberer", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", clobberer));
    storeRegister(b, r9, 123, "R9");
    b.CreateRetVoid();
  }

  // caller has:
  //   - bb_harmless: store @R9 then load @R9 (killed by local store -> MUST NOT be attributed)
  //   - bb_dead: use_empty load @R9 after call (dead -> MUST NOT be attributed)
  //   - bb_pad_push: load @R9 -> store to stack slot (real contributor!)
  llvm::Function *caller = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "caller", module);
  {
    auto *entry = llvm::BasicBlock::Create(context, "entry", caller);
    auto *harmless = llvm::BasicBlock::Create(context, "bb_harmless", caller);
    auto *padPush = llvm::BasicBlock::Create(context, "bb_pad_push", caller);
    auto *exit = llvm::BasicBlock::Create(context, "exit", caller);

    llvm::IRBuilder<> b(entry);
    llvm::Value *cond =
        b.CreateICmpNE(loadRegister(b, rax, "RAX"), b.getInt64(0));
    b.CreateCall(clobberer);
    // Dead load with no uses should be ignored.
    (void)loadRegister(b, r9, "R9", "dead_r9");
    b.CreateCondBr(cond, harmless, padPush);

    b.SetInsertPoint(harmless);
    storeRegister(b, r9, 42, "R9");
    llvm::Value *reloaded = loadRegister(b, r9, "R9", "reloaded_r9");
    storeRegisterValue(b, rax, reloaded, "RAX");
    b.CreateBr(exit);

    b.SetInsertPoint(padPush);
    llvm::Value *r9Val = loadRegister(b, r9, "R9", "pad_r9");
    llvm::Value *spVal = loadRegister(b, rsp, "RSP", "sp_val");
    llvm::Value *slot = b.CreateIntToPtr(
        b.CreateAdd(spVal, b.getInt64(-8)), llvm::PointerType::getUnqual(context));
    b.CreateStore(r9Val, slot);
    b.CreateBr(exit);

    b.SetInsertPoint(exit);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *r9Report = livenessOriginReport(summary, "R9");
  if (!expect(r9Report != nullptr, "missing R9 report in site attribution test")) {
    return false;
  }
  if (!expect(r9Report->Sources.size() == 1 &&
                  r9Report->Sources[0].FunctionName == "caller",
              "expected caller to be the only R9 source")) {
    return false;
  }
  const auto &src = r9Report->Sources[0];
  if (!expect(src.Sites.size() == 1,
              "expected exactly 1 contributing site (bb_pad_push only)")) {
    return false;
  }
  const auto &site = src.Sites[0];
  return expect(site.BlockName == "bb_pad_push",
                "expected contributing block to be bb_pad_push") &&
         expect(site.Kind == "local_read", "expected local_read kind") &&
         expect(site.SubKind == "stack_store",
                "expected stack_store sub-kind for stack push") &&
         expect(site.BitRange == "[0:64)", "expected [0:64) bit range") &&
         expect(src.ContributedMaskHex == "FFFFFFFFFFFFFFFF",
                "expected full 64-bit contributed mask");
}

bool testLivenessOriginDeadWriteAttribution() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-dead-write", context);
  attachTestAbi(module);
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  auto *i24Ty = llvm::Type::getIntNTy(context, 24);
  auto *i64Ty = llvm::Type::getInt64Ty(context);
  auto *ptrTy = llvm::PointerType::getUnqual(context);
  auto *prFn = llvm::Function::Create(
      llvm::FunctionType::get(i24Ty, {ptrTy, i64Ty}, false),
      llvm::GlobalValue::ExternalLinkage, "notdec.partial_read.i64.i24",
      module);
  auto *pwFn = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {ptrTy, i24Ty, i64Ty}, false),
      llvm::GlobalValue::ExternalLinkage, "notdec.partial_write.i64.i24",
      module);

  llvm::Function *clobberer = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "clobberer", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", clobberer));
    storeRegister(b, r10, 7, "R10");
    b.CreateRetVoid();
  }

  // reader reads R10[8:32) and R8[8:32), ANDs them, and writes to dead R8[8:32).
  llvm::Function *reader = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "reader", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", reader));
    llvm::Value *r10Hi = b.CreateCall(prFn, {r10, b.getInt64(8)});
    llvm::Value *r8Hi = b.CreateCall(prFn, {r8, b.getInt64(8)});
    llvm::Value *andHi = b.CreateAnd(r8Hi, r10Hi);
    b.CreateCall(pwFn, {r8, andHi, b.getInt64(8)});
    b.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "caller", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", caller));
    b.CreateCall(clobberer);
    b.CreateCall(reader);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *r10Report = livenessOriginReport(summary, "R10");
  if (!expect(r10Report != nullptr, "missing R10 report in dead-write test")) {
    return false;
  }
  if (!expect(r10Report->Sources.size() == 1 &&
                  r10Report->Sources[0].FunctionName == "reader",
              "expected reader to be the only R10 source")) {
    return false;
  }
  const auto &src = r10Report->Sources[0];
  if (!expect(src.DeadWriteOnly,
              "expected reader R10 source to be flagged DeadWriteOnly")) {
    return false;
  }
  if (!expect(src.Sites.size() == 1, "expected 1 site in dead-write test")) {
    return false;
  }
  const auto &site = src.Sites[0];
  return expect(site.FeedsDeadWriteOnly, "expected site FeedsDeadWriteOnly") &&
         expect(site.SubKind == "dead_write",
                "expected site SubKind dead_write") &&
         expect(site.Detail.find("dead@R8[8:32)") != std::string::npos,
                "expected dead@R8[8:32) in site detail");
}

bool testLivenessOriginEntryOnlyAnomalousRegister() {
  llvm::LLVMContext context;
  llvm::Module module("liveness-origin-entry-only", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  auto *voidFnTy = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  // No clobberer at all: R11 never creates a LiveOut edge, only an entry-only
  // MayUseEntry propagation chain leaf -> mid -> top.
  llvm::Function *leaf = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "leaf", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", leaf));
    llvm::Value *v = loadRegister(b, r11, "R11", "r11_in");
    storeRegisterValue(b, rax, v, "RAX");
    b.CreateRetVoid();
  }

  llvm::Function *mid = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::InternalLinkage, "mid", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", mid));
    b.CreateCall(leaf);
    b.CreateRetVoid();
  }

  llvm::Function *top = llvm::Function::Create(
      voidFnTy, llvm::GlobalValue::ExternalLinkage, "top", module);
  {
    llvm::IRBuilder<> b(llvm::BasicBlock::Create(context, "entry", top));
    b.CreateCall(mid);
    b.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterSummary summary =
      notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *r11Report = livenessOriginReport(summary, "R11");
  if (!expect(r11Report != nullptr, "missing entry-only R11 report")) {
    return false;
  }
  return expect(r11Report->EntryOnly, "expected R11 report to be EntryOnly") &&
         expect(r11Report->Sources.size() == 1 &&
                    r11Report->Sources[0].FunctionName == "leaf",
                "expected leaf to be the only R11 entry-only source") &&
         expect(r11Report->PassThrough == 1,
                "expected mid to be pass_through in entry-only R11 chain") &&
         expect(r11Report->UnexplainedSources.empty(),
                "expected no unexplained sources in entry-only R11 chain");
}

// FUN_298950 形态：真实入参 RSI 先存进 frame+8，槽地址经 ptrtoint 传给
// 调用点，之后又 load 回来写 ABI 输出 RAX 再 ret。这个槽不是栈对齐 padding：
// RSI 必须保持 MayUseEntry。第二个函数去掉 ptrtoint，单独覆盖"非成对
// push/pop 写 RAX 后直达 ret 也不能当死 pop"的安全条件。
bool testEscapedStackSlotReturnedInRaxIsNotStackAdjustment() {
  llvm::LLVMContext context;
  llvm::Module module("summary-escaped-slot-returned-in-rax", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  auto build = [&](llvm::StringRef name, bool escapeAddress) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
    llvm::Value *slot = builder.CreateConstGEP1_64(i8Type, frame, 8,
                                                   "frame.slot");
    builder.CreateStore(loadRegister(builder, rsi, "RSI", "rsi.entry"), slot);
    if (escapeAddress) {
      llvm::Value *address = builder.CreatePtrToInt(slot, i64Type, "slot.addr");
      storeRegisterValue(builder, rdx, address, "RDX");
    }
    llvm::Value *saved = builder.CreateLoad(i64Type, slot, "frame.reload");
    storeRegisterValue(builder, rax, saved, "RAX");
    builder.CreateRetVoid();
    return function;
  };
  build("escaped_slot_returned_in_rax", true);
  build("plain_slot_returned_in_rax", false);

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *escaped = functionSummary(summary, "escaped_slot_returned_in_rax");
  const auto *escapedRsi =
      escaped == nullptr ? nullptr : registerSummary(*escaped, "RSI");
  const auto *plain = functionSummary(summary, "plain_slot_returned_in_rax");
  const auto *plainRsi =
      plain == nullptr ? nullptr : registerSummary(*plain, "RSI");
  return expect(escapedRsi != nullptr, "missing escaped_slot/Rsi summary") &&
         expect(escapedRsi != nullptr && escapedRsi->MayUseEntry,
                "ptrtoint-escaped RSI slot was treated as stack padding") &&
         expect(plainRsi != nullptr, "missing plain_slot/Rsi summary") &&
         expect(plainRsi != nullptr && plainRsi->MayUseEntry,
                "RAX return from a non-stack-top slot lost the RSI entry read");
}

// badfieldspec 形态：单基本块读取 RDI/RSI，调用普通外部声明 @error()（没有
// 全局 NoReturn 属性）后被截断成 unreachable。这个可达的 unreachable 出口
// 必须像显式 noreturn 调用一样收集 MayUseEntry 并传播 NoReturn，否则该内部
// 函数的形参和 NoReturn 会全部丢失。
bool testReachableUnreachableExitKeepsEntryReadsAndNoReturn() {
  llvm::LLVMContext context;
  llvm::Module module("summary-reachable-unreachable-exit", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *badfieldspec = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "badfieldspec_like",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", badfieldspec);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rdiValue = loadRegister(builder, rdi, "RDI", "rdi.entry");
  llvm::Value *rsiValue = loadRegister(builder, rsi, "RSI", "rsi.entry");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "badfieldspec_sink");
  builder.CreateStore(rdiValue, sink);
  builder.CreateStore(rsiValue, sink);
  builder.CreateCall(voidType, external);
  builder.CreateUnreachable();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "calls_badfieldspec_like", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(voidType, badfieldspec);
  callerBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "badfieldspec_like");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, rdi->getName().str());
  const auto *rsiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, rsi->getName().str());
  return expect(fn != nullptr, "missing badfieldspec_like summary") &&
         expect(fn != nullptr && fn->NoReturn,
                "reachable unreachable exit did not propagate NoReturn") &&
         expect(rdiSummary != nullptr && rdiSummary->MayUseEntry,
                "reachable unreachable exit lost entry RDI") &&
         expect(rsiSummary != nullptr && rsiSummary->MayUseEntry,
                "reachable unreachable exit lost entry RSI");
}

const notdec::bin2llvm::NativeRegisterExternalCallsite *
knownVarArgCallsiteEvidence(
    const notdec::bin2llvm::NativeRegisterSummary &summary,
    const llvm::CallBase *call) {
  for (const auto &candidate : summary.ExternalCallsites) {
    if (candidate.Call == call &&
        candidate.Kind == notdec::bin2llvm::NativeRegisterExternalCallsiteKind::
                              KnownVarArg) {
      return &candidate;
    }
  }
  return nullptr;
}

// mov %rdi,%rcx 一类显式整寄存器拷贝：RCX 槽证据须同时是 LocalDefinition
// 与 ExplicitCopy，inferExternalCallShapes 的已知变参尾参规则才接纳。
bool testKnownVarArgTailAcceptsExplicitRegisterCopy() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-explicit-copy", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "fprintf_chk_like", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "gmp_die_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryRdi = loadRegister(builder, rdi, "RDI", "rdi.entry");
  storeRegisterValue(builder, rcx, entryRdi, "RCX");
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeExternalCallShape shape;
  shape.Inputs.push_back(registerInputSlot("RDI"));
  shape.Inputs.push_back(registerInputSlot("RSI"));
  shape.Inputs.push_back(registerInputSlot("RDX"));
  shape.VarArgInputs.push_back(registerInputSlot("RCX"));
  shape.FixedArgs = 3;
  shape.VarArg = true;

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.ExternalCallShapes.emplace("fprintf_chk_like", std::move(shape));
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *evidence = knownVarArgCallsiteEvidence(summary, call);
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *fn = functionSummary(summary, "gmp_die_like");
  const auto *rdiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDI");
  const auto *rcxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RCX");
  return expect(evidence != nullptr && evidence->Slots.size() == 1,
                "explicit copy vararg evidence missing") &&
         expect(evidence->Slots[0].Origin == Origin::LocalDefinition,
                "explicit copy RCX slot was not a local definition") &&
         expect(evidence->Slots[0].ExplicitCopy,
                "explicit copy RCX slot lost ExplicitCopy evidence") &&
         expect(evidence->Slots[0].ForwardedEntryLike,
                "explicit copy RCX slot was not forwarded-entry-like") &&
         expect(rdiSummary != nullptr && rdiSummary->MayUseEntry,
                "explicit copy did not record entry RDI read") &&
         expect(rcxSummary != nullptr && !rcxSummary->MayUseEntry,
                "explicit copy target RCX was marked as entry read");
}

// O0 rpl_fcntl_DUPFD 形状：mov %esi,-8(%rbp); mov -8(%rbp),%edx;
// xor %esi,%esi; call fcntl。窄入口值经帧槽转发到 RDX 后，RDX 槽须带
// 显式拷贝证据，RSI 入口读只应覆盖低 32 位（不得沿整寄存器扩散）。
bool testKnownVarArgTailNarrowEntryCopyThroughFrameSlot() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-narrow-frame-copy", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "fcntl_like", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "rpl_fcntl_dupfd_like",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(module, i64, i32,
                                                             64, 32);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(module, i64, i32,
                                                              64, 32);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64, -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  llvm::Value *esi = builder.CreateCall(
      partialRead,
      {rsi, llvm::ConstantInt::get(i64, 0)}, "esi.entry");
  builder.CreateStore(esi, slot);
  llvm::Value *loaded = builder.CreateLoad(i32, slot, "slot.load");
  builder.CreateCall(
      partialWrite,
      {rdx, loaded, llvm::ConstantInt::get(i64, 0)});
  builder.CreateCall(
      partialWrite,
      {rsi, llvm::ConstantInt::get(i32, 0), llvm::ConstantInt::get(i64, 0)});
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeExternalCallShape shape;
  shape.Inputs.push_back(registerInputSlot("RDI"));
  shape.Inputs.push_back(registerInputSlot("RSI"));
  shape.VarArgInputs.push_back(registerInputSlot("RDX"));
  shape.FixedArgs = 2;
  shape.VarArg = true;

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.ExternalCallShapes.emplace("fcntl_like", std::move(shape));
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *evidence = knownVarArgCallsiteEvidence(summary, call);
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *fn = functionSummary(summary, "rpl_fcntl_dupfd_like");
  const auto *rsiSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RSI");
  const auto *rdxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RDX");
  std::string rsiMask =
      rsiSummary == nullptr ? "" : rsiSummary->MayUseEntryMaskHex;
  std::transform(rsiMask.begin(), rsiMask.end(), rsiMask.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return expect(evidence != nullptr && evidence->Slots.size() == 1,
                "narrow frame copy vararg evidence missing") &&
         expect(evidence->Slots[0].Origin == Origin::LocalDefinition,
                "narrow frame copy RDX slot was not a local definition") &&
         expect(evidence->Slots[0].ExplicitCopy,
                "narrow frame copy RDX slot lost explicit-copy evidence") &&
         expect(rsiSummary != nullptr && rsiSummary->MayUseEntry,
                "narrow frame copy lost entry RSI read") &&
         expect(rsiMask == "ffffffff",
                "narrow frame copy widened RSI entry read past low 32 bits") &&
         expect(rdxSummary != nullptr && !rdxSummary->MayUseEntry,
                "narrow frame copy target RDX was marked as entry read");
}

// 未写入的入口透传槽只有在本函数确实读过该入口值（CallerInput）时才是
// 变参证据；从未读过的透传槽不得被捕获（否则凭空造入口读/gap_read）。
bool testKnownVarArgTailForwardedEntryNeedsCallerInput() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-forwarded-entry", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "printf_like", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "forwarded_tail_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryRsi = loadRegister(builder, rsi, "RSI", "rsi.entry");
  builder.CreateStore(entryRsi, sink);
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeExternalCallShape shape;
  shape.Inputs.push_back(registerInputSlot("RDI"));
  shape.VarArgInputs.push_back(registerInputSlot("RSI"));
  shape.VarArgInputs.push_back(registerInputSlot("RDX"));
  shape.FixedArgs = 1;
  shape.VarArg = true;

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.ExternalCallShapes.emplace("printf_like", std::move(shape));
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *evidence = knownVarArgCallsiteEvidence(summary, call);
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(evidence != nullptr && evidence->Slots.size() == 2,
                "forwarded entry vararg evidence missing") &&
         expect(evidence->Slots[0].Origin == Origin::ForwardedEntry &&
                    evidence->Slots[0].CallerInput &&
                    !evidence->Slots[0].ExplicitCopy,
                "read forwarded RSI slot lost CallerInput evidence") &&
         expect(evidence->Slots[1].Origin == Origin::ForwardedEntry &&
                    !evidence->Slots[1].CallerInput &&
                    !evidence->Slots[1].ExplicitCopy,
                "untouched RDX slot must not look like vararg evidence");
}

notdec::bin2llvm::NativeExternalCallShape knownVarArgConsumedTailShape() {
  notdec::bin2llvm::NativeExternalCallShape shape;
  shape.Inputs.push_back(registerInputSlot("RDI"));
  shape.Inputs.push_back(registerInputSlot("RSI"));
  shape.VarArgInputs.push_back(registerInputSlot("RDX"));
  shape.VarArgInputs.push_back(registerInputSlot("RCX"));
  shape.FixedArgs = 2;
  shape.VarArg = true;
  return shape;
}

// 采一次已知变参调用点证据（只读），用来断言槽的本地定义/已消费分类。
notdec::bin2llvm::NativeRegisterSummary collectKnownVarArgTailEvidence(
    llvm::Module &module, const std::string &calleeName,
    const notdec::bin2llvm::NativeExternalCallShape &callsiteShape) {
  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.ExternalCallShapes.emplace(calleeName, callsiteShape);
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  return notdec::bin2llvm::runNativeRegisterSummary(module, options);
}

unsigned countCallInsForRegister(llvm::Function &function,
                                 llvm::GlobalVariable *global) {
  unsigned count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info &&
        info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
        info->Global == global) {
      ++count;
    }
  }
  return count;
}

// 正例（O2 chcon::diropen 的已知外部变参形态）：flags 在 RDX 里算完后
// `mov %edx,%esi` 搬进固定参 RSI；RDX 的本地写已被这次读取消费，属于
// 临时/中转寄存器。已知变参尾参推断必须裁掉尾部这个 ConsumedLocal 槽，
// 只保留 2 个固定参数，Phase 1 不得再为 RDX 发 call_in。
bool testKnownVarArgTailDropsTrailingConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-consumed-tail", context);
  attachConsumedTailAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "__isoc99_sscanf", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "diropen_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, 0x1000, "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, rdx, "RDX", "rdx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64, 0x90900), "flags");
  storeRegisterValue(builder, rdx, flags, "RDX");
  llvm::Value *copied = loadRegister(builder, rdx, "RDX", "flags.copy");
  storeRegisterValue(builder, rsi, copied, "RSI");
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummary summary =
      collectKnownVarArgTailEvidence(module, "__isoc99_sscanf",
                                     knownVarArgConsumedTailShape());
  const auto *evidence = knownVarArgCallsiteEvidence(summary, call);
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  bool ok = expect(evidence != nullptr && evidence->Slots.size() == 2,
                   "consumed-tail vararg evidence missing") &&
            expect(evidence->Slots[0].UnitName == "RDX" &&
                       evidence->Slots[0].Origin == Origin::LocalDefinition &&
                       evidence->Slots[0].ConsumedLocal,
                   "consumed-tail RDX slot lost ConsumedLocal evidence");
  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("diropen_like");
  ok &= expect(function != nullptr, "consumed-tail caller disappeared");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(countCallInsForRegister(*function, rdx) == 0,
               "known vararg kept the trailing consumed RDX tail");
  ok &= expect(countCallInsForRegister(*function, rsi) == 1,
               "known vararg dropped the fixed RSI argument");
  return ok;
}

// 反例：已消费的 RDX 后面还有 RCX 的新值——RCX 是真实变参，不能因为尾部
// 规则把整段砍掉；RDX 也保持原样（只裁尾部连续段）。
bool testKnownVarArgTailKeepsConsumedLocalBeforeNewTail() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-consumed-before-new", context);
  attachConsumedTailAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "__isoc99_sscanf", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "diropen_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, 0x1000, "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, rdx, "RDX", "rdx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64, 0x90900), "flags");
  storeRegisterValue(builder, rdx, flags, "RDX");
  llvm::Value *copied = loadRegister(builder, rdx, "RDX", "flags.copy");
  storeRegisterValue(builder, rsi, copied, "RSI");
  storeRegister(builder, rcx, 7, "RCX");
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummary summary =
      collectKnownVarArgTailEvidence(module, "__isoc99_sscanf",
                                     knownVarArgConsumedTailShape());
  const auto *evidence = knownVarArgCallsiteEvidence(summary, call);
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  bool ok =
      expect(evidence != nullptr && evidence->Slots.size() == 2,
             "consumed-before-new vararg evidence missing") &&
      expect(evidence->Slots[0].ConsumedLocal &&
                 evidence->Slots[1].Origin == Origin::LocalDefinition &&
                 !evidence->Slots[1].ConsumedLocal,
             "consumed-before-new slots lost their origin/consumption");
  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("diropen_like");
  ok &= expect(function != nullptr, "consumed-before-new caller disappeared");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(countCallInsForRegister(*function, rdx) == 1,
               "trailing-trim rule dropped the consumed RDX slot early");
  ok &= expect(countCallInsForRegister(*function, rcx) == 1,
               "trailing-trim rule dropped a real RCX vararg");
  return ok;
}

// 反例：RDX 是独立计算、没有搬进固定参的新值（未被消费），必须保留为第 3 参。
bool testKnownVarArgTailKeepsIndependentComputedValue() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-independent-tail", context);
  attachConsumedTailAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "__isoc99_sscanf", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "diropen_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, 0x1000, "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, rdx, "RDX", "rdx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64, 0x90900), "flags");
  storeRegisterValue(builder, rdx, flags, "RDX");
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummary summary =
      collectKnownVarArgTailEvidence(module, "__isoc99_sscanf",
                                     knownVarArgConsumedTailShape());
  const auto *evidence = knownVarArgCallsiteEvidence(summary, call);
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  bool ok = expect(evidence != nullptr && evidence->Slots.size() == 2,
                   "independent-tail vararg evidence missing") &&
            expect(evidence->Slots[0].UnitName == "RDX" &&
                       evidence->Slots[0].Origin == Origin::LocalDefinition &&
                       !evidence->Slots[0].ConsumedLocal,
                   "independent RDX tail was misclassified as consumed");
  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("diropen_like");
  ok &= expect(function != nullptr, "independent-tail caller disappeared");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(countCallInsForRegister(*function, rdx) == 1,
               "independent RDX vararg was dropped");
  return ok;
}

// %al != 0 的调用点同时带浮点与整型变参：证据层须同时给出浮点槽与整型槽
// 的 LocalDefinition（infer 侧据此在收浮点尾巴后继续收集整型尾参）。
bool testKnownVarArgEvidenceHasFloatAndIntegerTails() {
  llvm::LLVMContext context;
  llvm::Module module("summary-vararg-float-int-evidence", context);
  attachExternalEvidenceAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 4608, 64);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "mixed_vararg_like",
      module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "mixed_tail_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rax, 1, "RAX");
  storeRegister(builder, rsi, 7, "RSI");
  llvm::StoreInst *zmmStore = storeRegisterValue(
      builder, zmm0,
      llvm::ConstantInt::get(zmmType,
                             llvm::APInt(512, 0x3ff0000000000000ULL)),
      "ZMM0");
  zmmStore->setMetadata(
      "notdec.register.float_write",
      llvm::MDNode::get(context, llvm::MDString::get(context, "1")));
  llvm::CallInst *call = builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterCallInputSlot floatSlot =
      registerInputSlot("ZMM0", 0, 512);
  floatSlot.Float = true;
  notdec::bin2llvm::NativeExternalCallShape shape;
  shape.Inputs.push_back(registerInputSlot("RDI"));
  shape.VarArgInputs.push_back(registerInputSlot("RSI"));
  shape.VarArgInputs.push_back(std::move(floatSlot));
  shape.FixedArgs = 1;
  shape.VarArg = true;

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.ExternalCallShapes.emplace("mixed_vararg_like", std::move(shape));
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *evidence = knownVarArgCallsiteEvidence(summary, call);
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(evidence != nullptr && evidence->Slots.size() == 2,
                "mixed vararg evidence missing") &&
         expect(evidence->Slots[0].Origin == Origin::LocalDefinition &&
                    !evidence->Slots[0].Float,
                "mixed vararg integer tail evidence was not local") &&
         expect(evidence->Slots[1].Origin == Origin::LocalDefinition &&
                    evidence->Slots[1].Float,
                "mixed vararg float tail evidence was not local float");
}

// -O0 形态回归（chmodat/chownat 等 EQ->NEQ）：mov %edi,-4(%rbp);
// mov -4(%rbp),%edi; call @unknown_ext。窄入口值经帧槽重载回同一
// caller-saved 寄存器是一次真实写，调用点证据须是 LocalDefinition，
// 不能被当成 Entry 写回恢复（ForwardedEntry），否则未知外部调用丢参数。
bool testO0NarrowEntryReloadIntoSameRegisterIsLocalDefinition() {
  llvm::LLVMContext context;
  llvm::Module module("summary-o0-narrow-reload-same-register", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "unknown_ext", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage,
      "o0_narrow_reload_rdi_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(module, i64, i32,
                                                             64, 32);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(module, i64, i32,
                                                              64, 32);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64, -4, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  llvm::Value *edi = builder.CreateCall(
      partialRead,
      {rdi, llvm::ConstantInt::get(i64, 0)}, "edi.entry");
  builder.CreateStore(edi, slot);
  llvm::Value *loaded = builder.CreateLoad(i32, slot, "slot.load");
  builder.CreateCall(
      partialWrite,
      {rdi, loaded, llvm::ConstantInt::get(i64, 0)});
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  options.ExternalEvidenceSlots = {registerInputSlot("RDI")};
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *callsite = unknownExternalCallsite(summary, "unknown_ext");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(callsite != nullptr,
                "O0 narrow reload missing unknown_ext evidence") &&
         expect(callsite->Slots.size() == 1,
                "O0 narrow reload evidence slot count mismatch") &&
         expect(callsite->Slots[0].Origin == Origin::LocalDefinition,
                "O0 narrow RDI reload into same register was not local");
}

// -O0 64 位形态：mov %rsi,-16(%rbp); mov -16(%rbp),%rsi;
// call @unknown_ext。整宽入口值经帧槽重载回同一 caller-saved 寄存器
// 同样是真实写，证据须是 LocalDefinition，不得走 Entry 恢复分支。
bool testO0FullWidthEntryReloadIntoSameRegisterIsLocalDefinition() {
  llvm::LLVMContext context;
  llvm::Module module("summary-o0-full-reload-same-register", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "unknown_ext", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage,
      "o0_full_reload_rsi_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::LoadInst *rsiEntry =
      loadRegister(builder, rsi, "RSI", "rsi.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry,
      llvm::ConstantInt::get(rsp->getValueType(), -16, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(rsiEntry, slot);
  llvm::LoadInst *loaded =
      builder.CreateLoad(rsi->getValueType(), slot, "slot.load");
  storeRegisterValue(builder, rsi, loaded, "RSI");
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  options.ExternalEvidenceSlots = {registerInputSlot("RSI")};
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *callsite = unknownExternalCallsite(summary, "unknown_ext");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  return expect(callsite != nullptr,
                "O0 full reload missing unknown_ext evidence") &&
         expect(callsite->Slots.size() == 1,
                "O0 full reload evidence slot count mismatch") &&
         expect(callsite->Slots[0].Origin == Origin::LocalDefinition,
                "O0 full RSI reload into same register was not local");
}

// -O0 形态回归（O0/b2sum::xdectoumax -> @FUN_de40）：mov %r9d,-0x34(%rbp);
// mov -0x34(%rbp),%eax; mov %eax,(%rsp); call @unknown_ext。caller-saved
// 入口 R9 的窄值经本地帧槽转发到传出栈槽 (%rsp)（callee 侧 stack+8，
// 第 7 个栈实参）是一次本地定义，证据须是 LocalDefinition；若帧槽/传出
// 槽被标 ForwardedEntry，栈实参会被当成未写透传而丢失。帧槽仍须保留
// StackSlots[R9]，load 侧才能追到入口值（MayUseEntry 只覆盖低 32 位）。
bool testO0CallerSavedEntryForwardedToOutgoingStackIsLocalDefinition() {
  llvm::LLVMContext context;
  llvm::Module module("summary-o0-caller-saved-outgoing-stack", context);
  attachX64OutgoingStackTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RAX");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "unknown_ext", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage,
      "o0_r9_forwarded_stack_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(module, i64, i32,
                                                              64, 32);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  // mov %r9d,-0x34(%rbp)
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64, -52, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  llvm::Value *r9d = builder.CreateCall(
      partialRead, {r9, llvm::ConstantInt::get(i64, 0)}, "r9d.entry");
  builder.CreateStore(r9d, slot);
  // mov -0x34(%rbp),%eax
  llvm::Value *eax = builder.CreateLoad(i32, slot, "eax");
  // mov %eax,(%rsp)：传出栈槽，callee 侧 stack+8（第 7 参）。
  llvm::Value *outgoing =
      builder.CreateIntToPtr(rspEntry, llvm::PointerType::get(context, 0));
  builder.CreateStore(eax, outgoing);
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.AttachMetadata = false;
  options.UnknownExternalInputPolicy =
      notdec::bin2llvm::NativeRegisterUnknownExternalInputPolicy::NoInputs;
  options.CollectExternalCallsiteEvidence = true;
  options.ExternalEvidenceSlots = {stackInputSlot(8)};
  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module, options);
  const auto *callsite = unknownExternalCallsite(summary, "unknown_ext");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *fn = functionSummary(summary, "o0_r9_forwarded_stack_caller");
  const auto *r9Summary = fn == nullptr ? nullptr : registerSummary(*fn, "R9");
  std::string r9Mask =
      r9Summary == nullptr ? "" : r9Summary->MayUseEntryMaskHex;
  std::transform(r9Mask.begin(), r9Mask.end(), r9Mask.begin(),
                 [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
  return expect(callsite != nullptr,
                "O0 outgoing stack missing unknown_ext evidence") &&
         expect(callsite->Slots.size() == 1,
                "O0 outgoing stack evidence slot count mismatch") &&
         expect(callsite->Slots[0].StackOffset == 8,
                "O0 outgoing stack evidence was not the stack+8 slot") &&
         expect(callsite->Slots[0].Origin == Origin::LocalDefinition,
                "O0 caller-saved R9 forwarded to outgoing stack was not local") &&
         expect(r9Summary != nullptr && r9Summary->MayUseEntry,
                "O0 outgoing stack lost entry R9 read") &&
         expect(r9Mask == "ffffffff",
                "O0 outgoing stack widened R9 entry read past low 32 bits");
}

// 宽窄部分写拷贝（源宽 512 > 目的宽 64）：movd %xmm2,%r15d 在 lift 中是
// partial_read.i512.i128(@ZMM2, 0) -> trunc i128 to i32 ->
// partial_write.i64.i32(@R15, %1, 0) + partial_write.i64.i32(@R15, 0, 32)。
// copyOrigin->Mask 是 512 位、writeMask 是 64 位，位宽未归一化时 & 会
// 触发 APInt 位宽断言/SIGSEGV。
bool testWideToNarrowPartialWriteCopyDoesNotCrash() {
  llvm::LLVMContext context;
  llvm::Module module("summary-wide-to-narrow-partial-copy", context);
  attachTestAbi(module);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::IntegerType::get(context, 128);
  llvm::GlobalVariable *zmm2 =
      createRegisterGlobal(module, "ZMM2", zmmType, 4736, 64);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage,
      "wide_to_narrow_partial_copy", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, zmm2->getType(), i128, 512, 128);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, r15->getType(), i32, 64, 32);
  llvm::Value *lane = builder.CreateCall(
      partialRead, {zmm2, llvm::ConstantInt::get(i64, 0)}, "zmm2.lane");
  llvm::Value *low32 = builder.CreateTrunc(lane, i32, "zmm2.lane.low32");
  builder.CreateCall(
      partialWrite, {r15, low32, llvm::ConstantInt::get(i64, 0)});
  builder.CreateCall(
      partialWrite,
      {r15, llvm::ConstantInt::get(i32, 0),
       llvm::ConstantInt::get(i64, 32)});
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "wide_to_narrow_partial_copy");
  const auto *zmm2Summary =
      fn == nullptr ? nullptr : registerSummary(*fn, "ZMM2");
  const auto *r15Summary =
      fn == nullptr ? nullptr : registerSummary(*fn, "R15");
  auto lower = [](std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch) {
                     return static_cast<char>(std::tolower(ch));
                   });
    return text;
  };
  std::string zmm2Read =
      zmm2Summary == nullptr ? "" : zmm2Summary->MayUseEntryMaskHex;
  std::string r15Entry =
      r15Summary == nullptr ? "" : r15Summary->MayBeEntryMaskHex;
  std::string r15Defined =
      r15Summary == nullptr ? "" : r15Summary->MayBeDefinedMaskHex;
  return expect(zmm2Summary != nullptr, "missing wide-to-narrow ZMM2 summary") &&
         expect(zmm2Summary->MayUseEntry,
                "wide-to-narrow copy lost ZMM2 entry read") &&
         expect(lower(zmm2Read) == std::string(32, 'f'),
                "wide-to-narrow copy did not restrict ZMM2 entry read to low 128 bits") &&
         expect(zmm2Summary->MayBeEntry,
                "wide-to-narrow copy killed untouched ZMM2 bits") &&
         expect(!zmm2Summary->MayBeDefined,
                "wide-to-narrow copy marked ZMM2 as modified") &&
         expect(r15Summary != nullptr, "missing wide-to-narrow R15 summary") &&
         expect(!r15Summary->MayUseEntry,
                "wide-to-narrow copy counted R15 as entry read") &&
         expect(!r15Summary->MayBeEntry,
                "wide-to-narrow copy left R15 entry bits after two 32-bit writes") &&
         expect(r15Summary->MayBeDefined,
                "wide-to-narrow copy did not modify R15") &&
         expect(lower(r15Entry) == "",
                "wide-to-narrow copy kept R15 entry mask") &&
         expect(lower(r15Defined) == "ffffffffffffffff",
                "wide-to-narrow copy did not define both R15 halves");
}

// 反向宽窄部分写拷贝（源宽 64 < 目的宽 512）：movd %eax,%xmm0 是
// partial_read.i64.i32(@RAX, 0) -> zext i32 to i128 ->
// partial_write.i512.i128(@ZMM0, %1, 0)。64 位源掩码归一化到 512 位后
// 只覆盖低 32 位，不得把低 128 位整段写当成源寄存器整段入口拷贝。
bool testNarrowToWidePartialWriteCopyDoesNotCrash() {
  llvm::LLVMContext context;
  llvm::Module module("summary-narrow-to-wide-partial-copy", context);
  attachTestAbi(module);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::IntegerType::get(context, 128);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 4608, 64);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage,
      "narrow_to_wide_partial_copy", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i32, 64, 32);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, zmm0->getType(), i128, 512, 128);
  llvm::Value *eax = builder.CreateCall(
      partialRead, {rax, llvm::ConstantInt::get(i64, 0)}, "eax");
  llvm::Value *zext = builder.CreateZExt(eax, i128, "eax.wide");
  builder.CreateCall(
      partialWrite, {zmm0, zext, llvm::ConstantInt::get(i64, 0)});
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "narrow_to_wide_partial_copy");
  const auto *raxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RAX");
  const auto *zmm0Summary =
      fn == nullptr ? nullptr : registerSummary(*fn, "ZMM0");
  auto lower = [](std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char ch) {
                     return static_cast<char>(std::tolower(ch));
                   });
    return text;
  };
  std::string raxRead =
      raxSummary == nullptr ? "" : raxSummary->MayUseEntryMaskHex;
  std::string zmm0Entry =
      zmm0Summary == nullptr ? "" : zmm0Summary->MayBeEntryMaskHex;
  std::string zmm0Defined =
      zmm0Summary == nullptr ? "" : zmm0Summary->MayBeDefinedMaskHex;
  return expect(raxSummary != nullptr, "missing narrow-to-wide RAX summary") &&
         expect(raxSummary->MayUseEntry,
                "narrow-to-wide copy lost RAX entry read") &&
         expect(lower(raxRead) == "ffffffff",
                "narrow-to-wide copy widened RAX entry read past low 32 bits") &&
         expect(raxSummary->MayBeEntry,
                "narrow-to-wide copy killed untouched RAX bits") &&
         expect(!raxSummary->MayBeDefined,
                "narrow-to-wide copy marked RAX as modified") &&
         expect(zmm0Summary != nullptr, "missing narrow-to-wide ZMM0 summary") &&
         expect(!zmm0Summary->MayUseEntry,
                "narrow-to-wide copy counted ZMM0 as entry read") &&
         expect(zmm0Summary->MayBeEntry,
                "narrow-to-wide copy killed untouched ZMM0 high bits") &&
         expect(zmm0Summary->MayBeDefined,
                "narrow-to-wide copy did not modify ZMM0") &&
         expect(lower(zmm0Entry) ==
                    std::string(96, 'f') + std::string(32, '0'),
                "narrow-to-wide copy cleared bits beyond the written 128-bit lane") &&
         expect(lower(zmm0Defined) == std::string(32, 'f'),
                "narrow-to-wide copy did not restrict ZMM0 write to low 128 bits");
}

// 共享 DAG 的 Add/Sub 偏移链（含较深链）仍必须正确追到入口寄存器值并
// 精确抵消偏移，验证迭代化 + memo 后的 entryValueOrigin 语义与原递归一致。
bool testSharedEntryOriginDagChainSummary() {
  llvm::LLVMContext context;
  llvm::Module module("summary-shared-entry-origin-dag", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "shared_entry_origin_dag",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rbxEntry = loadRegister(builder, rbx, "RBX", "rbx.entry");

  // 50 层共享上升链；多条下降链都引用同一个 up 节点，覆盖共享 DAG 节点
  // 被反复查询的情形，并让总递归深度超过 100 层。
  llvm::Value *up = rbxEntry;
  for (int i = 0; i < 50; ++i) {
    up = builder.CreateAdd(up, llvm::ConstantInt::get(i64, 1), "up");
  }
  llvm::Value *last = nullptr;
  for (int chain = 0; chain < 6; ++chain) {
    llvm::Value *down = up;
    for (int i = 0; i < 50; ++i) {
      down = builder.CreateSub(down, llvm::ConstantInt::get(i64, 1), "down");
    }
    last = down;
  }
  storeRegisterValue(builder, rbx, last, "RBX");
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "shared_entry_origin_dag");
  const auto *rbxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RBX");
  return expect(rbxSummary != nullptr, "missing DAG RBX summary") &&
         expect(rbxSummary->MayBeEntry,
                "shared DAG offset chain lost entry RBX value") &&
         expect(!rbxSummary->MayBeDefined,
                "shared DAG offset chain was treated as local definition") &&
         expect(rbxSummary->MayUseEntry,
                "shared DAG offset chain lost entry RBX read");
}

// 同块内先读入口值（并让 entryValueOrigin 缓存它），随后覆写该寄存器并
// 重新读入：新读出的值绝不能被当成入口值，缓存必须严格随 ValueOrigins 失效。
bool testEntryOriginCacheInvalidatedAfterRegisterOverwrite() {
  llvm::LLVMContext context;
  llvm::Module module("summary-entry-origin-overwrite", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage,
      "entry_origin_cache_overwrite", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress =
      builder.CreateAdd(rspEntry, llvm::ConstantInt::get(i64, -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  llvm::LoadInst *first = loadRegister(builder, rbx, "RBX", "rbx.first");
  builder.CreateStore(first, slot);
  storeRegister(builder, rbx, 42, "RBX");
  // 覆盖保存槽，避免出口把 ABI Unaffected 的 RBX 当作隐式恢复。
  builder.CreateStore(llvm::ConstantInt::get(i64, 7), slot);
  llvm::LoadInst *after = loadRegister(builder, rbx, "RBX", "rbx.after");
  builder.CreateStore(after, sink);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn = functionSummary(summary, "entry_origin_cache_overwrite");
  const auto *rbxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RBX");
  return expect(rbxSummary != nullptr, "missing overwrite RBX summary") &&
         expect(rbxSummary->MayBeDefined,
                "RBX overwrite was not marked defined") &&
         expect(!rbxSummary->MayUseEntry,
                "reload after overwrite returned stale entry origin");
}

// 分支汇合会从目标 State 的 ValueOrigins 中删掉仅一条路径存在的值；
// 此前该值在左分支已被 memo 缓存。汇合后的 PHI 使用该值时必须重新查询并
// 得到 nullopt，绝不能命中陈旧缓存把 RBX 记成入口读。
// 入口的共有 RDI 入口读会被两分支继承并在 merge 后继续使用，因此 join
// 删掉 RBX 的 ValueOrigin 后 ValueOrigins 仍非空，确保测试走到
// ValueOriginsVersion 失效检查，而不是被 valueOriginsEmpty() 早退掩盖。
bool testEntryOriginCacheInvalidatedAcrossJoin() {
  llvm::LLVMContext context;
  llvm::Module module("summary-entry-origin-join-invalidation", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *rdiSink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "rdi.sink");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage,
      "entry_origin_cache_join_invalidation", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);
  llvm::IRBuilder<> entryBuilder(entry);
  // 两分支共有且 merge 后继续观察的无关入口读：保证 join 只删掉 RBX 的
  // ValueOrigin 后 ValueOrigins 仍非空，不会触发 valueOriginsEmpty() 早退。
  llvm::LoadInst *rdiEntry =
      loadRegister(entryBuilder, rdi, "RDI", "rdi.entry");
  entryBuilder.CreateCondBr(entryBuilder.getTrue(), left, right);
  llvm::IRBuilder<> leftBuilder(left);
  llvm::LoadInst *rspEntry =
      loadRegister(leftBuilder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress =
      leftBuilder.CreateAdd(rspEntry, llvm::ConstantInt::get(i64, -8, true));
  llvm::Value *slot = leftBuilder.CreateIntToPtr(
      slotAddress, llvm::PointerType::get(context, 0));
  llvm::LoadInst *v = loadRegister(leftBuilder, rbx, "RBX", "rbx.left");
  leftBuilder.CreateStore(v, slot);
  leftBuilder.CreateStore(rdiEntry, rdiSink);
  leftBuilder.CreateBr(merge);
  llvm::IRBuilder<> rightBuilder(right);
  rightBuilder.CreateStore(rdiEntry, rdiSink);
  rightBuilder.CreateBr(merge);
  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *phi =
      mergeBuilder.CreatePHI(i64, 2, "joined");
  phi->addIncoming(v, left);
  phi->addIncoming(llvm::ConstantInt::get(i64, 0), right);
  mergeBuilder.CreateStore(phi, sink);
  mergeBuilder.CreateStore(rdiEntry, rdiSink);
  mergeBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterSummary(module);
  const auto *fn =
      functionSummary(summary, "entry_origin_cache_join_invalidation");
  const auto *rbxSummary =
      fn == nullptr ? nullptr : registerSummary(*fn, "RBX");
  return expect(rbxSummary != nullptr, "missing join RBX summary") &&
         expect(!rbxSummary->MayUseEntry,
                "join-erased ValueOrigin returned stale cached entry origin");
}

int main() {
  bool ok = true;
  ok &= testKilledReadDoesNotBecomeInput();
  ok &= testPartialWriteDoesNotReadEntryByItself();
  ok &= testPartialWriteBitwiseReadEntry();
  ok &= testPartialReadReadsEntry();
  ok &= testKnownVarArgExternalKeepsFullInputBits();
  ok &= testUnknownExternalNoInputsDoesNotReadAbiArguments();
  ok &= testKnownExternalShapeReadsOnlyDeclaredRegister();
  ok &= testKnownVarArgUsesFixedThenCallsiteInputs();
  ok &= testUnknownExternalCallsiteEvidenceClassifiesOrigins();
  ok &= testI386AlignedStackCallsiteEvidenceUsesCurrentEsp();
  ok &= testI386TailStackCallsiteEvidenceKeepsCalleeOffset();
  ok &= testI386RewrittenFrameStackEvidenceMatchesAllocaSlot();
  ok &= testCalleeReadPropagatesToCallerEntry();
  ok &= testSparseJoinKeepsUntouchedPath();
  ok &= testTopDownLivenessKeepsOnlyUsedReturn();
  ok &= testRootLivenessSkipsFloatOnlyAbiOutput();
  ok &= testSavedRegisterRestoreIsPreserved();
  ok &= testOverwrittenSavedRegisterSlotIsNotPreserved();
  ok &= testStackAdjustmentPushIsNotEntryRead();
  ok &= testCallerSavedSaveRestoreIsEntryRead();
  ok &= testStackAdjustmentPopUseKeepsEntryRead();
  ok &= testImplicitCalleeSavedRestoreIsPreserved();
  ok &= testLivenessOriginCalleeMayUseEntryThroughCaller();
  ok &= testLivenessOriginCycleFindsLocalReader();
  ok &= testLivenessOriginKilledCalleeMayUseEntryNotAdded();
  ok &= testLivenessOriginExternalArgSource();
  ok &= testLivenessOriginSelfRecursionEntryRead();
  ok &= testLivenessOriginSiteAttribution();
  ok &= testLivenessOriginDeadWriteAttribution();
  ok &= testLivenessOriginEntryOnlyAnomalousRegister();
  ok &= testSelfRecursionPreservesUntouchedRegister();
  ok &= testMutualRecursionStillFindsRealWrite();
  ok &= testMutualRecursionSpillNotTreatedAsStackPadding();
  ok &= testInternalVarArgSpillNotTreatedAsStackPadding();
  ok &= testUnaffectedCalleeMayUseEntryPropagatesToCaller();
  ok &= testEscapedStackSlotReturnedInRaxIsNotStackAdjustment();
  ok &= testReachableUnreachableExitKeepsEntryReadsAndNoReturn();
  ok &= testKnownVarArgTailAcceptsExplicitRegisterCopy();
  ok &= testKnownVarArgTailNarrowEntryCopyThroughFrameSlot();
  ok &= testKnownVarArgTailForwardedEntryNeedsCallerInput();
  ok &= testKnownVarArgTailDropsTrailingConsumedLocal();
  ok &= testKnownVarArgTailKeepsConsumedLocalBeforeNewTail();
  ok &= testKnownVarArgTailKeepsIndependentComputedValue();
  ok &= testKnownVarArgEvidenceHasFloatAndIntegerTails();
  ok &= testO0NarrowEntryReloadIntoSameRegisterIsLocalDefinition();
  ok &= testO0FullWidthEntryReloadIntoSameRegisterIsLocalDefinition();
  ok &= testO0CallerSavedEntryForwardedToOutgoingStackIsLocalDefinition();
  ok &= testWideToNarrowPartialWriteCopyDoesNotCrash();
  ok &= testNarrowToWidePartialWriteCopyDoesNotCrash();
  ok &= testSharedEntryOriginDagChainSummary();
  ok &= testEntryOriginCacheInvalidatedAfterRegisterOverwrite();
  ok &= testEntryOriginCacheInvalidatedAcrossJoin();
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
