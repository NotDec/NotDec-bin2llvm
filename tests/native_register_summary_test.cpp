#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterSummary.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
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


unsigned countNarrowReadCalls(llvm::Function &function,
                               llvm::GlobalVariable *global,
                               uint64_t bitOffset, uint32_t readWidth) {
  unsigned count = 0;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> read =
          notdec::bin2llvm::parseNativeRegisterPartialRead(*call);
      if (read && read->Global == global && read->BitOffset == bitOffset &&
          read->ReadWidth == readWidth) {
        ++count;
      }
    }
  }
  return count;
}

bool testNarrowPartialAccessesNarrowsReadWidth() {
  llvm::LLVMContext context;
  llvm::Module module("summary-narrow-partial-read", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "narrow_read_sink");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_read", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i32Type, 64, 32);
  llvm::Value *read = builder.CreateCall(
      partialRead, {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "read32");
  builder.CreateStore(builder.CreateTrunc(read, i8Type), sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.NarrowPartialAccesses = true;
  (void)notdec::bin2llvm::runNativeRegisterSummary(module, options);
  llvm::Function *rewritten = module.getFunction("narrow_read");
  if (rewritten == nullptr) {
    return expect(false, "narrow read function disappeared");
  }
  // 读收窄成 i8，低 8 位以外没人观察；宽读不该留下。
  const bool narrowed =
      countNarrowReadCalls(*rewritten, rax, 0, 8) == 1 &&
      countNarrowReadCalls(*rewritten, rax, 0, 32) == 0;
  // 收窄后的读要有 zext 胶水接回原宽度。
  bool hasGlue = false;
  for (llvm::BasicBlock &block : *rewritten) {
    for (llvm::Instruction &inst : block) {
      auto *zext = llvm::dyn_cast<llvm::ZExtInst>(&inst);
      if (zext != nullptr && zext->getSrcTy()->isIntegerTy(8) &&
          zext->getDestTy()->isIntegerTy(32)) {
        hasGlue = true;
      }
    }
  }
  return expect(narrowed, "partial read was not narrowed to the observed byte") &&
         expect(hasGlue, "narrowed read has no zero extension glue") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after read narrowing");
}

bool testNarrowPartialAccessesNarrowsWriteValue() {
  llvm::LLVMContext context;
  llvm::Module module("summary-narrow-partial-write", context);
  attachTestAbi(module);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *source = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "narrow_write_source");
  auto *sink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "narrow_write_sink");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_write", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateLoad(i64Type, source, "value64");
  builder.CreateStore(value, r10);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, r10->getType(), i8Type, 64, 8);
  llvm::Value *read = builder.CreateCall(
      partialRead,
      {r10, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "read8");
  builder.CreateStore(read, sink);
  // 函数出口的 RAX 是 ABI 返回值，默认满宽被需求；先用一个覆盖写把出口需求
  // 挡掉，否则第一个 store 的观察位永远是满宽。
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0), r10);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.NarrowPartialAccesses = true;
  (void)notdec::bin2llvm::runNativeRegisterSummary(module, options);
  if (::getenv("NOTDEC_DUMP_TEST_IR") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  llvm::Function *rewritten = module.getFunction("narrow_write");
  if (rewritten == nullptr) {
    return expect(false, "narrow write function disappeared");
  }
  // 写值收窄成 trunc+zext：整寄存器 store 还在，但写入值只保留低 8 位，
  // 高位按 0 扩展（定义范围不变）。
  llvm::StoreInst *registerStore = nullptr;
  for (llvm::BasicBlock &block : *rewritten) {
    for (llvm::Instruction &inst : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store != nullptr && registerStore == nullptr &&
          store->getPointerOperand()->stripPointerCasts() == r10) {
        registerStore = store;
      }
    }
  }
  bool narrowedValue = false;
  if (registerStore != nullptr) {
    auto *zext = llvm::dyn_cast<llvm::ZExtInst>(registerStore->getValueOperand());
    auto *trunc = zext == nullptr ? nullptr
                                  : llvm::dyn_cast<llvm::TruncInst>(zext->getOperand(0));
    narrowedValue = zext != nullptr && trunc != nullptr &&
                    trunc->getSrcTy() == i64Type &&
                    trunc->getDestTy() == i8Type && zext->getDestTy() == i64Type;
  }
  return expect(registerStore != nullptr,
                "write narrowing dropped the whole register store") &&
         expect(narrowedValue,
                "register store value was not truncated to the observed byte") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after write narrowing");
}




// B 模式：partial_write 真改声明宽度（.i32 → .i8），未写位保留旧值。
bool testNarrowPartialAccessesShrinksWriteDeclaredWidth() {
  llvm::LLVMContext context;
  llvm::Module module("summary-narrow-write-declared", context);
  attachTestAbi(module);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *source = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "declared_write_source");
  auto *sink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "declared_write_sink");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_write_declared", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, r10->getType(), i32Type, 64, 32);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, r10->getType(), i8Type, 64, 8);
  llvm::Value *value = builder.CreateTrunc(
      builder.CreateLoad(i64Type, source, "source"), i32Type, "value32");
  builder.CreateCall(partialWrite,
                     {r10, value, llvm::ConstantInt::get(i64Type, 0)});
  llvm::Value *read = builder.CreateCall(
      partialRead, {r10, llvm::ConstantInt::get(i64Type, 0)}, "read8");
  builder.CreateStore(read, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.NarrowPartialAccesses = true;
  (void)notdec::bin2llvm::runNativeRegisterSummary(module, options);
  llvm::Function *rewritten = module.getFunction("narrow_write_declared");
  if (rewritten == nullptr) {
    return expect(false, "declared write function disappeared");
  }
  bool shrunk = false;
  bool keptWide = false;
  for (llvm::BasicBlock &block : *rewritten) {
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterPartialWriteInfo> write =
          notdec::bin2llvm::parseNativeRegisterPartialWrite(*call);
      if (!write || write->Global != r10) {
        continue;
      }
      if (write->WriteWidth == 8) {
        shrunk = true;
      }
      if (write->WriteWidth == 32) {
        keptWide = true;
      }
    }
  }
  return expect(shrunk, "partial write declared width was not shrunk to i8") &&
         expect(!keptWide, "narrowed partial write kept the i32 declaration") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after declared write width test");
}

// §8.1：出口需求（返回槽/callee-saved 透传）要的位不能被写窄化清零。
bool testNarrowPartialAccessesKeepsLiveOutWide() {
  llvm::LLVMContext context;
  llvm::Module module("summary-narrow-live-out", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *source = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "live_out_source");
  auto *sink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "live_out_sink");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_live_out", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateLoad(i64Type, source, "value64");
  builder.CreateStore(value, rax);
  // 函数内只观察低字节，但 RAX 是 ABI 返回值：出口要整条 64 位。
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i8Type, 64, 8);
  llvm::Value *read = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "read8");
  builder.CreateStore(read, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.NarrowPartialAccesses = true;
  (void)notdec::bin2llvm::runNativeRegisterSummary(module, options);
  llvm::Function *rewritten = module.getFunction("narrow_live_out");
  if (rewritten == nullptr) {
    return expect(false, "live-out function disappeared");
  }
  llvm::StoreInst *registerStore = nullptr;
  for (llvm::BasicBlock &block : *rewritten) {
    for (llvm::Instruction &inst : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store != nullptr && registerStore == nullptr &&
          store->getPointerOperand()->stripPointerCasts() == rax) {
        registerStore = store;
      }
    }
  }
  // 写入值必须保持原样（不能被 trunc+zext 截成低 8 位）。
  const bool keptWide = registerStore != nullptr &&
                        registerStore->getValueOperand() == value;
  return expect(keptWide,
                "register store feeding the ABI return value was narrowed") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after live-out test");
}

// §8.3：喂地址的寄存器值必须满宽需求，不能被"窄观察"带到窄化。
bool testNarrowPartialAccessesKeepsAddressChainWide() {
  llvm::LLVMContext context;
  llvm::Module module("summary-narrow-address-chain", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink8 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "address_sink8");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "address_sink32");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_address_chain", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateLoad(i64Type, rax, "reg64");
  // 同一条值既当地址（必须满宽）又取低字节（窄观察）。
  llvm::Value *pointer = builder.CreateIntToPtr(value, builder.getPtrTy());
  builder.CreateStore(builder.CreateLoad(i8Type, pointer, "byte"), sink8);
  builder.CreateStore(builder.CreateTrunc(value, i32Type), sink32);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterSummaryOptions options;
  options.NarrowPartialAccesses = true;
  (void)notdec::bin2llvm::runNativeRegisterSummary(module, options);
  llvm::Function *rewritten = module.getFunction("narrow_address_chain");
  if (rewritten == nullptr) {
    return expect(false, "address chain function disappeared");
  }
  // 整寄存器 load 必须保持满宽（不能被窄化成 partial_read）。
  bool keptWideLoad = false;
  for (llvm::BasicBlock &block : *rewritten) {
    for (llvm::Instruction &inst : block) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load != nullptr && load->getType() == i64Type &&
          load->getPointerOperand()->stripPointerCasts() == rax) {
        keptWideLoad = true;
      }
    }
  }
  return expect(keptWideLoad,
                "address-feeding register load was narrowed") &&
         expect(countNarrowReadCalls(*rewritten, rax, 0, 8) == 0,
                "address-feeding register read was narrowed to a byte") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after address chain test");
}

// 注意：这是 "runNativeRegisterSummary 的 API 默认" 测试（默认 false）。
// register-elimination 的生产默认在 NativeRegisterEliminationConfig 里是 true。
bool testNarrowPartialAccessesOffByDefault() {
  llvm::LLVMContext context;
  llvm::Module module("summary-narrow-partial-default", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "narrow_default_sink");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_default", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i32Type, 64, 32);
  llvm::Value *read = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "read32");
  builder.CreateStore(builder.CreateTrunc(read, i8Type), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeRegisterSummary(module);
  llvm::Function *rewritten = module.getFunction("narrow_default");
  return expect(rewritten != nullptr, "default narrow function disappeared") &&
         expect(countNarrowReadCalls(*rewritten, rax, 0, 32) == 1,
                "default summary narrowed partial reads without opting in") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after default narrow test");
}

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

int main() {
  bool ok = true;
  ok &= testKilledReadDoesNotBecomeInput();
  ok &= testPartialWriteDoesNotReadEntryByItself();
  ok &= testPartialWriteBitwiseReadEntry();
  ok &= testNarrowPartialAccessesNarrowsReadWidth();
  ok &= testNarrowPartialAccessesNarrowsWriteValue();
  ok &= testNarrowPartialAccessesOffByDefault();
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
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
