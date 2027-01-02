#include "notdec-bin2llvm/core/NativePipeline.h"
#include "notdec-bin2llvm/core/NativePipelineSpec.h"
#include "notdec-bin2llvm/link/NativeAddressResolver.h"
#include "notdec-bin2llvm/passes/rodata/NativeRodataMaterialize.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Verifier.h"

#include <algorithm>
#include <cstring>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

using namespace notdec::bin2llvm;

bool expect(bool condition, const std::string &message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
  }
  return condition;
}

void putBytes(std::vector<uint8_t> &buffer, uint64_t segmentStart,
              uint64_t address, llvm::ArrayRef<uint8_t> bytes) {
  const size_t offset = static_cast<size_t>(address - segmentStart);
  std::copy(bytes.begin(), bytes.end(), buffer.begin() + offset);
}

void putString(std::vector<uint8_t> &buffer, uint64_t segmentStart,
               uint64_t address, const char *text) {
  const size_t length = std::strlen(text) + 1;
  putBytes(buffer, segmentStart, address,
           llvm::ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(text),
                                   length));
}

llvm::CallInst *findCall(llvm::Function *function,
                         llvm::StringRef calleeName) {
  if (function == nullptr) {
    return nullptr;
  }
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == calleeName) {
      return call;
    }
  }
  return nullptr;
}

llvm::SmallVector<llvm::CallInst *, 16>
findCalls(llvm::Function *function, llvm::StringRef calleeName) {
  llvm::SmallVector<llvm::CallInst *, 16> calls;
  if (function == nullptr) {
    return calls;
  }
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == calleeName) {
      calls.push_back(call);
    }
  }
  return calls;
}

llvm::GlobalVariable *
ptrToIntGlobal(llvm::Value *value, llvm::StringRef expectedName,
               unsigned expectedBits) {
  auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(value);
  if (expression == nullptr ||
      expression->getOpcode() != llvm::Instruction::PtrToInt ||
      !expression->getType()->isIntegerTy(expectedBits)) {
    return nullptr;
  }
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(expression->getOperand(0));
  if (global == nullptr || global->getName() != expectedName) {
    return nullptr;
  }
  return global;
}

bool isConstantIntValue(llvm::Value *value, uint64_t expected) {
  auto *integer = llvm::dyn_cast<llvm::ConstantInt>(value);
  return integer != nullptr && integer->getZExtValue() == expected;
}

bool verifyModuleOk(llvm::Module &module, const std::string &label) {
  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  bool ok = expect(!verifyFailed, label + " verify");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool matchesVTableAddressPointGEP(llvm::Value *value,
                                  llvm::StringRef globalName,
                                  uint64_t expectedIndex,
                                  uint64_t expectedWords) {
  auto *gep = llvm::dyn_cast_or_null<llvm::GEPOperator>(value);
  if (gep == nullptr || !gep->isInBounds() || gep->getNumIndices() != 3) {
    return false;
  }
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(gep->getPointerOperand());
  if (global == nullptr || global->getName() != globalName) {
    return false;
  }
  auto *structTy =
      llvm::dyn_cast<llvm::StructType>(gep->getSourceElementType());
  if (structTy == nullptr || structTy->getNumElements() != 1) {
    return false;
  }
  auto *arrayTy =
      llvm::dyn_cast<llvm::ArrayType>(structTy->getElementType(0));
  if (arrayTy == nullptr || !arrayTy->getElementType()->isPointerTy() ||
      arrayTy->getNumElements() != expectedWords) {
    return false;
  }
  for (unsigned index : {0u, 1u}) {
    auto *indexValue =
        llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(index + 1));
    if (indexValue == nullptr || indexValue->getZExtValue() != 0) {
      return false;
    }
  }
  auto *elementIndex =
      llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(3));
  return elementIndex != nullptr &&
         elementIndex->getZExtValue() == expectedIndex;
}

bool isPtrToIntVTableAddressPoint(llvm::Value *value,
                                  llvm::StringRef globalName,
                                  uint64_t expectedIndex,
                                  uint64_t expectedWords,
                                  unsigned expectedBits) {
  auto *expression = llvm::dyn_cast_or_null<llvm::ConstantExpr>(value);
  if (expression == nullptr ||
      expression->getOpcode() != llvm::Instruction::PtrToInt ||
      !expression->getType()->isIntegerTy(expectedBits)) {
    return false;
  }
  return matchesVTableAddressPointGEP(expression->getOperand(0), globalName,
                                      expectedIndex, expectedWords);
}

llvm::ConstantArray *getVTableWords(llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return nullptr;
  }
  auto *initializer =
      llvm::dyn_cast<llvm::ConstantStruct>(global->getInitializer());
  if (initializer == nullptr || initializer->getNumOperands() != 1) {
    return nullptr;
  }
  return llvm::dyn_cast<llvm::ConstantArray>(initializer->getOperand(0));
}

bool isIntToPtrWord(llvm::Constant *value, int64_t expected,
                    unsigned expectedBits = 64) {
  auto *expression = llvm::dyn_cast_or_null<llvm::ConstantExpr>(value);
  if (expression == nullptr ||
      expression->getOpcode() != llvm::Instruction::IntToPtr) {
    return false;
  }
  auto *integer =
      llvm::dyn_cast<llvm::ConstantInt>(expression->getOperand(0));
  return integer != nullptr && integer->getBitWidth() == expectedBits &&
         integer->getSExtValue() == expected &&
         expression->getType()->isPointerTy();
}

CxxVTableSlotEntry makeVTableSlot(CxxVTableSlotTargetKind kind,
                                  uint64_t targetAddress = 0,
                                  std::string targetName = {}) {
  CxxVTableSlotEntry slot;
  slot.TargetKind = kind;
  slot.TargetAddress = targetAddress;
  slot.TargetName = std::move(targetName);
  slot.IsPureVirtual = kind == CxxVTableSlotTargetKind::PureVirtual;
  slot.IsExternal = kind == CxxVTableSlotTargetKind::ExternalFunction ||
                    kind == CxxVTableSlotTargetKind::PltStub;
  return slot;
}

CxxVTableSubTableEntry makeVTableSubTable(
    uint64_t groupStart, uint64_t headerAddress,
    std::vector<int64_t> leading, int64_t offsetToTop,
    uint64_t typeInfoAddress, std::string typeInfoSymbol, bool hasRtti,
    std::vector<CxxVTableSlotEntry> slots, uint64_t pointerSize = 8) {
  const uint64_t PtrSize = pointerSize;
  CxxVTableSubTableEntry subTable;
  subTable.HeaderAddress = headerAddress;
  subTable.GroupStartAddress =
      headerAddress - leading.size() * PtrSize;
  subTable.AddressPoint = headerAddress + 2 * PtrSize;
  subTable.HeaderWordIndex = (headerAddress - groupStart) / PtrSize;
  subTable.AddressPointWordIndex =
      (subTable.AddressPoint - groupStart) / PtrSize;
  subTable.OffsetToTop = offsetToTop;
  subTable.TypeInfoAddress = typeInfoAddress;
  subTable.TypeInfoSymbol = std::move(typeInfoSymbol);
  subTable.HasRtti = hasRtti;
  subTable.LeadingOffsetWords = std::move(leading);
  for (size_t index = 0; index < slots.size(); ++index) {
    slots[index].Index = static_cast<uint32_t>(index);
  }
  subTable.Slots = std::move(slots);
  return subTable;
}

void addVTableGroup(NativeAddressResolver &resolver, uint64_t headerAddress,
                    uint64_t totalWordCount,
                    std::vector<CxxVTableSubTableEntry> subTables) {
  CxxVTableGroupEntry group;
  group.HeaderAddress = headerAddress;
  group.TotalWordCount = totalWordCount;
  group.SubTables = std::move(subTables);
  resolver.addCxxVTableGroup(std::move(group));
}

bool checkStringGlobal(llvm::Module &module, llvm::StringRef name,
                       llvm::StringRef expectedContents) {
  bool ok = true;
  llvm::GlobalVariable *global = module.getNamedGlobal(name);
  ok &= expect(global != nullptr, "string global exists");
  if (global == nullptr) {
    return false;
  }
  ok &= expect(global->isConstant(), "string global is constant");
  ok &= expect(global->hasPrivateLinkage(), "string global is private");
  ok &= expect(global->hasGlobalUnnamedAddr(), "string global is unnamed_addr");
  ok &= expect(global->getAlign() == llvm::Align(1),
               "string global alignment is 1");
  auto *data =
      llvm::dyn_cast<llvm::ConstantDataArray>(global->getInitializer());
  ok &= expect(data != nullptr && data->isCString(),
               "string global initializer is a C string");
  if (data != nullptr && data->isCString()) {
    ok &= expect(data->getAsCString() == expectedContents,
                 "string global contents match");
  }
  return ok;
}

llvm::LoadInst *findFirstLoad(llvm::Function *function) {
  if (function == nullptr) {
    return nullptr;
  }
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      return load;
    }
  }
  return nullptr;
}

bool testPointerWidth64() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-materialize-64", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x4000;
  constexpr uint64_t DataEnd = 0x5200;
  std::vector<uint8_t> segmentBytes(DataEnd - DataStart, 0);
  putString(segmentBytes, DataStart, 0x4000, "outside-rodata");
  putString(segmentBytes, DataStart, 0x5000, "hello rodata");
  putString(segmentBytes, DataStart, 0x5010, "direct");
  putString(segmentBytes, DataStart, 0x5020, "fmt=%s\n");
  const uint8_t rawData[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  putBytes(segmentBytes, DataStart, 0x5040,
           llvm::ArrayRef<uint8_t>(rawData, 8));
  putString(segmentBytes, DataStart, 0x5060, "relocstr");
  const uint8_t ambiguousBytes[4] = {0xff, 0xfe, 0xfd, 0xfc};
  putBytes(segmentBytes, DataStart, 0x5070,
           llvm::ArrayRef<uint8_t>(ambiguousBytes, 4));
  putString(segmentBytes, DataStart, 0x5080, "abc");
  const uint8_t ceData[8] = {9, 10, 11, 12, 13, 14, 15, 16};
  putBytes(segmentBytes, DataStart, 0x50a0,
           llvm::ArrayRef<uint8_t>(ceData, 8));

  std::vector<uint8_t> textBytes(0x20, 0);
  putString(textBytes, 0x2000, 0x2000, "textstr");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(0x5000, 0x200);
  resolver.addReadOnlyMemorySegment(0x2000, textBytes,
                                    /*executable=*/true);
  resolver.addInternalFunction(0x2000, "FUN_text");
  resolver.addRelocatedSlotRange(0x5060, 8);
  resolver.addRelocatedSlotRange(0x5082, 1);

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::Function *sinkPtr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_ptr", module);
  llvm::IRBuilder<> builder(context);

  // 1) Call argument / select / store / phi string candidates + exclusions.
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64, llvm::Type::getInt1Ty(context), ptrTy},
                              false),
      llvm::GlobalValue::InternalLinkage, "caller", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", caller));
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x5000)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x5000)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x5020)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x5060)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x5080)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x4000)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x2000)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 42)});
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x5040)});
  llvm::Value *selected =
      builder.CreateSelect(caller->getArg(1),
                           llvm::ConstantInt::get(i64, 0x5000),
                           caller->getArg(0));
  builder.CreateCall(sinkI64, {selected});
  builder.CreateStore(llvm::ConstantInt::get(i64, 0x5000), caller->getArg(2));
  builder.CreateRetVoid();

  // 2) Direct inttoptr instruction to a string.
  llvm::Function *directString = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "direct_string", module);
  llvm::BasicBlock *directStringEntry =
      llvm::BasicBlock::Create(context, "entry", directString);
  auto *stringPtr = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x5010), ptrTy, "itp.str",
      directStringEntry);
  builder.SetInsertPoint(directStringEntry);
  builder.CreateCall(sinkPtr, {stringPtr});
  builder.CreateRetVoid();

  // 3) Direct inttoptr ConstantExpr to non-string data; two access sizes
  // exercise upgrading the single deduplicated global.  A separate address
  // exercises ConstantExpr inttoptr materialization.
  llvm::Function *directData32 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "direct_data32", module);
  llvm::BasicBlock *directData32Entry =
      llvm::BasicBlock::Create(context, "entry", directData32);
  auto *dataPtr32 = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x5040), ptrTy, "itp.data32",
      directData32Entry);
  builder.SetInsertPoint(directData32Entry);
  llvm::Value *loaded32 = builder.CreateLoad(i32, dataPtr32);
  builder.CreateCall(
      sinkI64,
      {builder.CreateZExt(loaded32, i64, "data32.wide")});
  builder.CreateRetVoid();

  llvm::Function *directData64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "direct_data64", module);
  llvm::BasicBlock *directData64Entry =
      llvm::BasicBlock::Create(context, "entry", directData64);
  auto *dataPtr64 = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x5040), ptrTy, "itp.data64",
      directData64Entry);
  builder.SetInsertPoint(directData64Entry);
  llvm::Value *loaded64 = builder.CreateLoad(i64, dataPtr64);
  builder.CreateCall(sinkI64, {loaded64});
  builder.CreateRetVoid();

  llvm::Function *directDataExpr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "direct_data_ce", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", directDataExpr));
  llvm::Constant *ceDataPtr = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(i64, 0x50a0), ptrTy);
  llvm::Value *ceLoaded = builder.CreateLoad(i32, ceDataPtr);
  builder.CreateCall(sinkI64,
                     {builder.CreateZExt(ceLoaded, i64, "ce.wide")});
  builder.CreateRetVoid();

  // 4) Ambiguous direct data pointer use: passed to a call without a known
  // read size must stay untouched.
  llvm::Function *ambiguous = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "ambiguous_ptr", module);
  llvm::BasicBlock *ambiguousEntry =
      llvm::BasicBlock::Create(context, "entry", ambiguous);
  auto *ambiguousPtr = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x5070), ptrTy, "itp.ambiguous",
      ambiguousEntry);
  builder.SetInsertPoint(ambiguousEntry);
  builder.CreateCall(sinkPtr, {ambiguousPtr});
  builder.CreateRetVoid();

  // 5) PHI incoming string constant.
  llvm::Function *phiFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {llvm::Type::getInt1Ty(context), i64},
                              false),
      llvm::GlobalValue::InternalLinkage, "phi_fn", module);
  llvm::BasicBlock *phiEntry =
      llvm::BasicBlock::Create(context, "entry", phiFunction);
  llvm::BasicBlock *phiLeft =
      llvm::BasicBlock::Create(context, "left", phiFunction);
  llvm::BasicBlock *phiRight =
      llvm::BasicBlock::Create(context, "right", phiFunction);
  llvm::BasicBlock *phiJoin =
      llvm::BasicBlock::Create(context, "join", phiFunction);
  builder.SetInsertPoint(phiEntry);
  builder.CreateCondBr(phiFunction->getArg(0), phiLeft, phiRight);
  builder.SetInsertPoint(phiLeft);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiRight);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiJoin);
  llvm::PHINode *phi = builder.CreatePHI(i64, 2, "p");
  phi->addIncoming(llvm::ConstantInt::get(i64, 0x5000), phiLeft);
  phi->addIncoming(phiFunction->getArg(1), phiRight);
  builder.CreateCall(sinkI64, {phi});
  builder.CreateRetVoid();

  // 6) Arithmetic/bitwise/compare/switch operands must never be rewritten.
  llvm::Function *arith = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::InternalLinkage, "arith_fn", module);
  llvm::BasicBlock *arithEntry =
      llvm::BasicBlock::Create(context, "entry", arith);
  llvm::BasicBlock *arithDefault =
      llvm::BasicBlock::Create(context, "default", arith);
  llvm::BasicBlock *arithCase =
      llvm::BasicBlock::Create(context, "case", arith);
  builder.SetInsertPoint(arithEntry);
  llvm::Value *add =
      builder.CreateAdd(arith->getArg(0), llvm::ConstantInt::get(i64, 0x5000));
  llvm::Value *sub =
      builder.CreateSub(llvm::ConstantInt::get(i64, 0x5020), arith->getArg(0));
  llvm::Value *andInst =
      builder.CreateAnd(arith->getArg(0), llvm::ConstantInt::get(i64, 0x5000));
  llvm::Value *compare = builder.CreateICmpEQ(
      arith->getArg(0), llvm::ConstantInt::get(i64, 0x5000));
  (void)compare;
  auto *switchInst =
      builder.CreateSwitch(arith->getArg(0), arithDefault, 1);
  switchInst->addCase(llvm::cast<llvm::ConstantInt>(
                          llvm::ConstantInt::get(i64, 0x5000)),
                      arithCase);
  builder.SetInsertPoint(arithDefault);
  builder.CreateCall(sinkI64, {add});
  builder.CreateRetVoid();
  builder.SetInsertPoint(arithCase);
  builder.CreateCall(sinkI64, {sub});
  builder.CreateCall(sinkI64, {andInst});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.CallArgumentStringsRewritten >= 3,
               "call argument string rewrite count");
  ok &= expect(summary.IntToPtrRewritten == 3,
               "direct inttoptr instructions rewritten");
  ok &= expect(summary.ConstantExprIntToPtrRewritten == 1,
               "direct inttoptr constant expressions rewritten");
  ok &= expect(summary.DataGlobalsUpgraded == 1,
               "data global upgraded to larger access size");
  ok &= expect(summary.SkippedAmbiguousData >= 1,
               "ambiguous pointer data skipped");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "module verifies after materialization");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }

  // Strings present with the right properties.
  ok &= checkStringGlobal(module, ".str.5000", "hello rodata");
  ok &= checkStringGlobal(module, ".str.5010", "direct");
  ok &= checkStringGlobal(module, ".str.5020", "fmt=%s\n");
  ok &= expect(module.getNamedGlobal(".str.5060") == nullptr,
               "relocated string is not materialized");
  ok &= expect(module.getNamedGlobal(".str.5080") == nullptr,
               "string crossing a relocated slot is not materialized");
  ok &= expect(module.getNamedGlobal(".str.4000") == nullptr,
               "non-.rodata string is not materialized");
  ok &= expect(module.getNamedGlobal(".str.2000") == nullptr,
               "executable .text string is not materialized");
  ok &= expect(module.getNamedGlobal(".str.5040") == nullptr,
               "non-string data is not materialized as a string");
  ok &= expect(module.getNamedGlobal("__notdec_rodata_5070") == nullptr,
               "ambiguous non-string data is not materialized");

  llvm::GlobalVariable *stringGlobal = module.getNamedGlobal(".str.5000");
  ok &= expect(stringGlobal != nullptr, "string global 0x5000 exists");
  if (stringGlobal != nullptr) {
    auto calls = findCalls(caller, "sink_i64");
    ok &= expect(calls.size() == 10, "caller has expected sink calls");
    if (calls.size() == 10) {
      ok &= expect(ptrToIntGlobal(calls[0]->getArgOperand(0),
                                  ".str.5000", 64) == stringGlobal,
                   "first call argument materialized");
      ok &= expect(ptrToIntGlobal(calls[1]->getArgOperand(0),
                                  ".str.5000", 64) == stringGlobal,
                   "duplicate call argument reuses global");
      ok &= expect(ptrToIntGlobal(calls[2]->getArgOperand(0),
                                  ".str.5020", 64) != nullptr,
                   "second string call argument materialized");
      ok &= expect(isConstantIntValue(calls[3]->getArgOperand(0), 0x5060),
                   "relocated slot constant untouched");
      ok &= expect(isConstantIntValue(calls[4]->getArgOperand(0), 0x5080),
                   "string crossing relocation untouched");
      ok &= expect(isConstantIntValue(calls[5]->getArgOperand(0), 0x4000),
                   "non-.rodata constant untouched");
      ok &= expect(isConstantIntValue(calls[6]->getArgOperand(0), 0x2000),
                   "executable .text constant untouched");
      ok &= expect(isConstantIntValue(calls[7]->getArgOperand(0), 42),
                   "small integer untouched");
      ok &= expect(isConstantIntValue(calls[8]->getArgOperand(0), 0x5040),
                   "non-string data call argument untouched");
    }
    auto *selectInst = llvm::dyn_cast<llvm::SelectInst>(selected);
    ok &= expect(selectInst != nullptr,
                 "select instruction remains for rewritten arm");
    if (selectInst != nullptr) {
      ok &= expect(ptrToIntGlobal(selectInst->getTrueValue(), ".str.5000",
                                  64) == stringGlobal,
                   "select arm materialized");
    }
    // Store value operand.
    for (llvm::Instruction &instruction : llvm::instructions(caller)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        ok &= expect(ptrToIntGlobal(store->getValueOperand(), ".str.5000",
                                    64) == stringGlobal,
                     "store value operand materialized");
      }
    }
    ok &= expect(phi != nullptr, "phi exists");
    if (phi != nullptr) {
      ok &= expect(ptrToIntGlobal(phi->getIncomingValue(0), ".str.5000", 64) ==
                       stringGlobal,
                   "phi incoming string materialized");
      ok &= expect(phi->getIncomingValue(1) == phiFunction->getArg(1),
                   "phi dynamic incoming preserved");
    }
  }

  // Direct inttoptr instruction replaced by the string global pointer.
  ok &= expect(findCall(directString, "sink_ptr") != nullptr,
               "direct string sink call exists");
  if (llvm::CallInst *sinkCall = findCall(directString, "sink_ptr")) {
    ok &= expect(
        llvm::dyn_cast<llvm::GlobalVariable>(sinkCall->getArgOperand(0)) ==
            module.getNamedGlobal(".str.5010"),
        "direct inttoptr instruction replaced by string global");
  }
  for (llvm::Instruction &instruction : llvm::instructions(directString)) {
    ok &= expect(!llvm::isa<llvm::IntToPtrInst>(&instruction),
                 "direct inttoptr instruction erased");
  }

  // Data global [8 x i8] with exact prefix bytes, shared by both accesses.
  llvm::GlobalVariable *dataGlobal =
      module.getNamedGlobal("__notdec_rodata_5040");
  ok &= expect(dataGlobal != nullptr, "non-string data global exists");
  if (dataGlobal != nullptr) {
    ok &= expect(dataGlobal->isConstant(), "data global is constant");
    ok &= expect(dataGlobal->hasPrivateLinkage(), "data global is private");
    ok &= expect(dataGlobal->getUnnamedAddr() ==
                     llvm::GlobalValue::UnnamedAddr::None,
                 "data global is not unnamed_addr");
    auto *data = llvm::dyn_cast<llvm::ConstantDataArray>(
        dataGlobal->getInitializer());
    ok &= expect(data != nullptr && data->getNumElements() == 8,
                 "data global has upgraded size 8");
    if (data != nullptr && data->getNumElements() == 8) {
      for (unsigned index = 0; index < 8; ++index) {
        ok &= expect(data->getElementAsInteger(index) == index + 1,
                     "data global byte matches rodata");
      }
    }
    llvm::LoadInst *load32 = findFirstLoad(directData32);
    llvm::LoadInst *load64 = findFirstLoad(directData64);
    ok &= expect(load32 != nullptr && load32->getPointerOperand() == dataGlobal,
                 "load i32 uses data global");
    ok &= expect(load64 != nullptr && load64->getPointerOperand() == dataGlobal,
                 "load i64 uses upgraded data global");
  }
  llvm::GlobalVariable *ceDataGlobal =
      module.getNamedGlobal("__notdec_rodata_50a0");
  ok &= expect(ceDataGlobal != nullptr, "ConstantExpr data global exists");
  if (ceDataGlobal != nullptr) {
    llvm::LoadInst *ceLoad = findFirstLoad(directDataExpr);
    ok &= expect(ceLoad != nullptr &&
                     ceLoad->getPointerOperand() == ceDataGlobal,
                 "load via inttoptr ConstantExpr uses data global");
  }

  // Ambiguous non-string direct pointer stays as inttoptr.
  bool ambiguousStillIntToPtr = false;
  for (llvm::Instruction &instruction : llvm::instructions(ambiguous)) {
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction)) {
      ambiguousStillIntToPtr =
          isConstantIntValue(intToPtr->getOperand(0), 0x5070);
    }
  }
  ok &= expect(ambiguousStillIntToPtr,
               "ambiguous inttoptr non-string data left untouched");

  // Arithmetic/bitwise/compare/switch operands stay numeric constants.
  bool foundAdd = false;
  bool foundSub = false;
  bool foundAnd = false;
  bool foundCmp = false;
  bool foundSwitch = false;
  for (llvm::Instruction &instruction : llvm::instructions(arith)) {
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&instruction)) {
      if (binary->getOpcode() == llvm::Instruction::Add) {
        foundAdd = isConstantIntValue(binary->getOperand(1), 0x5000);
      } else if (binary->getOpcode() == llvm::Instruction::Sub) {
        foundSub = isConstantIntValue(binary->getOperand(0), 0x5020);
      } else if (binary->getOpcode() == llvm::Instruction::And) {
        foundAnd = isConstantIntValue(binary->getOperand(1), 0x5000);
      }
    } else if (auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(&instruction)) {
      foundCmp = isConstantIntValue(icmp->getOperand(1), 0x5000);
    } else if (auto *switchInst =
                   llvm::dyn_cast<llvm::SwitchInst>(&instruction)) {
      foundSwitch =
          switchInst->getNumCases() == 1 &&
          switchInst->case_begin()->getCaseValue()->getZExtValue() == 0x5000;
    }
  }
  ok &= expect(foundAdd, "add constant operand untouched");
  ok &= expect(foundSub, "sub constant operand untouched");
  ok &= expect(foundAnd, "and constant operand untouched");
  ok &= expect(foundCmp, "icmp constant operand untouched");
  ok &= expect(foundSwitch, "switch case constant untouched");
  return ok;
}

bool testPastNulAndUnsafeIntToPtrUses() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-past-nul", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x6000;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  putString(segmentBytes, DataStart, 0x6000, "aa");
  putString(segmentBytes, DataStart, 0x6020, "bb");
  putString(segmentBytes, DataStart, 0x6040, "cc");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::PointerType *ptrAs1 = llvm::PointerType::get(context, 1);
  llvm::Function *sinkPtr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_ptr", module);
  llvm::Function *sinkAs1 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrAs1}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_as1", module);
  llvm::IRBuilder<> builder(context);

  // gep +3 past the NUL of a 3-byte "aa\0" string followed by an unknown use.
  llvm::Function *pastNul = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "gep_past_nul", module);
  llvm::BasicBlock *pastNulEntry =
      llvm::BasicBlock::Create(context, "entry", pastNul);
  auto *pastNulPtr = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x6000), ptrTy, "itp", pastNulEntry);
  builder.SetInsertPoint(pastNulEntry);
  llvm::Value *pastNulGep = builder.CreateGEP(
      i8, pastNulPtr, {llvm::ConstantInt::get(i64, 3)}, "q");
  builder.CreateCall(sinkPtr, {pastNulGep});
  builder.CreateRetVoid();

  // Pointer-use chain deeper than MaxPointerUseDepth (8) must not assume a
  // safe zero offset.
  llvm::Function *deepChain = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "deep_chain", module);
  llvm::BasicBlock *deepEntry =
      llvm::BasicBlock::Create(context, "entry", deepChain);
  auto *deepPtr = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x6020), ptrTy, "itp", deepEntry);
  builder.SetInsertPoint(deepEntry);
  llvm::Value *deepCurrent = deepPtr;
  for (unsigned index = 0; index < 10; ++index) {
    deepCurrent = builder.CreateGEP(
        i8, deepCurrent, {llvm::ConstantInt::get(i64, 0)}, "g");
  }
  builder.CreateCall(sinkPtr, {deepCurrent});
  builder.CreateRetVoid();

  // inttoptr into a non-zero address space must not be replaced by an AS0
  // global pointer.
  llvm::Function *as1Fn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "as1_inttoptr", module);
  llvm::BasicBlock *as1Entry =
      llvm::BasicBlock::Create(context, "entry", as1Fn);
  auto *as1Ptr = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x6040), ptrAs1, "itp.as1", as1Entry);
  builder.SetInsertPoint(as1Entry);
  builder.CreateCall(sinkAs1, {as1Ptr});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(module.getNamedGlobal(".str.6000") == nullptr,
               "gep past NUL string was not materialized");
  ok &= expect(module.getNamedGlobal(".str.6020") == nullptr,
               "deep pointer-use chain string was not materialized");
  ok &= expect(module.getNamedGlobal(".str.6040") == nullptr,
               "non-zero address space inttoptr string was not materialized");
  ok &= expect(summary.StringGlobalsCreated == 0,
               "no string globals created for unsafe pointer uses");
  ok &= expect(summary.IntToPtrRewritten == 0,
               "unsafe inttoptr instructions left untouched");

  bool pastNulStillIntToPtr = false;
  for (llvm::Instruction &instruction : llvm::instructions(pastNul)) {
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction)) {
      pastNulStillIntToPtr = isConstantIntValue(intToPtr->getOperand(0), 0x6000);
    }
  }
  ok &= expect(pastNulStillIntToPtr, "gep past NUL inttoptr remained");
  bool deepStillIntToPtr = false;
  for (llvm::Instruction &instruction : llvm::instructions(deepChain)) {
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction)) {
      deepStillIntToPtr = isConstantIntValue(intToPtr->getOperand(0), 0x6020);
    }
  }
  ok &= expect(deepStillIntToPtr, "deep chain inttoptr remained");
  bool as1StillIntToPtr = false;
  for (llvm::Instruction &instruction : llvm::instructions(as1Fn)) {
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction)) {
      as1StillIntToPtr = isConstantIntValue(intToPtr->getOperand(0), 0x6040);
    }
  }
  ok &= expect(as1StillIntToPtr, "non-zero address space inttoptr remained");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "past NUL module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testEmptyImmutableDataRanges() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-no-ranges", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x5000;
  std::vector<uint8_t> segmentBytes(0x40, 0);
  putString(segmentBytes, DataStart, 0x5000, "hello");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  ok &= expect(!resolver.isImmutableDataAddress(0x5000),
               "segment without immutable data range is not materializable");
  ok &= expect(!resolver.readImmutableDataPrefix(0x5000, 16).has_value(),
               "prefix read requires an explicit immutable data range");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::Function *sinkPtr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_ptr", module);
  llvm::IRBuilder<> builder(context);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "no_range_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  auto *ptr = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x5000), ptrTy, "itp", entry);
  builder.SetInsertPoint(entry);
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x5000)});
  builder.CreateCall(sinkPtr, {ptr});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(module.getNamedGlobal(".str.5000") == nullptr,
               "read-only segment without immutable range not materialized");
  ok &= expect(module.getNamedGlobal("__notdec_rodata_5000") == nullptr,
               "no data global created without immutable data range");
  ok &= expect(summary.StringGlobalsCreated == 0 &&
                   summary.DataGlobalsCreated == 0,
               "no globals created for empty immutable data ranges");
  llvm::CallInst *intCall = findCall(function, "sink_i64");
  ok &= expect(intCall != nullptr &&
                   isConstantIntValue(intCall->getArgOperand(0), 0x5000),
               "integer call argument remained without immutable range");
  bool intToPtrRemained = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction)) {
      intToPtrRemained = isConstantIntValue(intToPtr->getOperand(0), 0x5000);
    }
  }
  ok &= expect(intToPtrRemained,
               "inttoptr remained without immutable data range");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "no-range module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testReturnStringMaterialization() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-ret-string", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x5200;
  std::vector<uint8_t> segmentBytes(0x20, 0);
  putString(segmentBytes, DataStart, 0x5200, "retstr");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "return_string", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateRet(llvm::ConstantInt::get(i64, 0x5200));

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= checkStringGlobal(module, ".str.5200", "retstr");
  ok &= expect(summary.OtherOperandStringsRewritten == 1,
               "return string operand counted as rewritten");
  auto *ret = llvm::dyn_cast<llvm::ReturnInst>(
      function->getEntryBlock().getTerminator());
  ok &= expect(ret != nullptr &&
                   ptrToIntGlobal(ret->getReturnValue(), ".str.5200", 64) !=
                       nullptr,
               "return i64 <va> string materialized");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "return string module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testConstantExprSkippedAndOverride() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-ce-skip", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x5000;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  const uint8_t ceBytes[8] = {9, 10, 11, 12, 13, 14, 15, 16};
  putBytes(segmentBytes, DataStart, 0x50a0,
           llvm::ArrayRef<uint8_t>(ceBytes, 8));

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::Constant *sharedExpr = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(i64, 0x50a0), ptrTy);
  llvm::IRBuilder<> builder(context);

  auto makeLoadFn = [&](llvm::StringRef name) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    builder.SetInsertPoint(entry);
    llvm::Value *loaded = builder.CreateLoad(i32, sharedExpr);
    builder.CreateCall(sinkI64,
                       {builder.CreateZExt(loaded, i64, "wide")});
    builder.CreateRetVoid();
    return function;
  };

  llvm::Function *normalFn = makeLoadFn("ce_load_normal");
  llvm::Function *overrideFn = makeLoadFn("ce_load_override");
  overrideFn->setMetadata("notdec.override",
                          llvm::MDNode::get(context, {}));
  llvm::Function *skippedFn = makeLoadFn("ce_load_skipped");

  std::set<std::string> skipFunctions{"ce_load_skipped"};
  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  options.SkipFunctions = &skipFunctions;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  llvm::GlobalVariable *dataGlobal =
      module.getNamedGlobal("__notdec_rodata_50a0");
  ok &= expect(dataGlobal != nullptr,
               "ConstantExpr shared data global exists");
  ok &= expect(summary.ConstantExprIntToPtrRewritten == 1 &&
                   summary.DataGlobalsCreated == 1,
               "ConstantExpr materialization counts");
  llvm::LoadInst *normalLoad = findFirstLoad(normalFn);
  llvm::LoadInst *overrideLoad = findFirstLoad(overrideFn);
  llvm::LoadInst *skippedLoad = findFirstLoad(skippedFn);
  ok &= expect(normalLoad != nullptr &&
                   normalLoad->getPointerOperand() == dataGlobal,
               "normal function ConstantExpr operand rewritten");
  ok &= expect(overrideLoad != nullptr &&
                   overrideLoad->getPointerOperand() == sharedExpr,
               "override function ConstantExpr operand untouched");
  ok &= expect(skippedLoad != nullptr &&
                   skippedLoad->getPointerOperand() == sharedExpr,
               "skipped function ConstantExpr operand untouched");
  ok &= expect(!sharedExpr->use_empty(),
               "shared ConstantExpr still used by skipped/override functions");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "skipped ConstantExpr module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testConstantExprGlobalInitializerUntouched() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-ce-init", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x5000;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  putString(segmentBytes, DataStart, 0x5010, "direct");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *sinkPtr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_ptr", module);
  llvm::Constant *sharedExpr = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(i64, 0x5010), ptrTy);
  auto *alias = new llvm::GlobalVariable(
      module, ptrTy, /*isConstant=*/true, llvm::GlobalValue::PrivateLinkage,
      sharedExpr, "ce_alias");
  llvm::IRBuilder<> builder(context);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "ce_call_normal", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  builder.SetInsertPoint(entry);
  builder.CreateCall(sinkPtr, {sharedExpr});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  runNativeRodataMaterialize(module, options);

  ok &= checkStringGlobal(module, ".str.5010", "direct");
  llvm::CallInst *call = findCall(function, "sink_ptr");
  ok &= expect(call != nullptr &&
                   llvm::dyn_cast<llvm::GlobalVariable>(
                       call->getArgOperand(0)) ==
                       module.getNamedGlobal(".str.5010"),
               "function ConstantExpr operand rewritten to string global");
  ok &= expect(alias->getInitializer() == sharedExpr,
               "global initializer ConstantExpr left untouched");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "ConstantExpr initializer module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testPointerWidth32() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-materialize-32", context);
  module.setDataLayout("e-p:32:32");

  std::vector<uint8_t> dataBytes(0x100, 0);
  putString(dataBytes, 0x4000, 0x4040, "i386 fmt");
  std::vector<uint8_t> textBytes(0x20, 0);
  putString(textBytes, 0x1000, 0x1000, "text32");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(4);
  resolver.addReadOnlyMemorySegment(0x4000, dataBytes);
  resolver.addImmutableDataRange(0x4000, 0x100);
  resolver.addReadOnlyMemorySegment(0x1000, textBytes,
                                    /*executable=*/true);

  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *sinkI32 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i32", module);
  llvm::Function *sinkPtr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_ptr", module);
  llvm::IRBuilder<> builder(context);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "caller32", module);
  llvm::BasicBlock *entry32 =
      llvm::BasicBlock::Create(context, "entry", function);
  auto *ptr32 = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i32, 0x4040), ptrTy, "itp32", entry32);
  builder.SetInsertPoint(entry32);
  builder.CreateCall(sinkI32, {llvm::ConstantInt::get(i32, 0x4040)});
  builder.CreateCall(sinkI32, {llvm::ConstantInt::get(i32, 0x1000)});
  builder.CreateCall(sinkPtr, {ptr32});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  runNativeRodataMaterialize(module, options);

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "32-bit module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }

  ok &= checkStringGlobal(module, ".str.4040", "i386 fmt");
  auto calls = findCalls(function, "sink_i32");
  ok &= expect(calls.size() == 2, "32-bit sink calls present");
  if (calls.size() == 2) {
    ok &= expect(ptrToIntGlobal(calls[0]->getArgOperand(0), ".str.4040", 32) !=
                     nullptr,
                 "32-bit call argument materialized with i32 ptrtoint");
    ok &= expect(isConstantIntValue(calls[1]->getArgOperand(0), 0x1000),
                 "32-bit executable .text constant untouched");
  }
  llvm::CallInst *sinkPtrCall = findCall(function, "sink_ptr");
  ok &= expect(sinkPtrCall != nullptr, "32-bit ptr sink call exists");
  if (sinkPtrCall != nullptr) {
    ok &= expect(
        llvm::dyn_cast<llvm::GlobalVariable>(sinkPtrCall->getArgOperand(0)) ==
            module.getNamedGlobal(".str.4040"),
        "32-bit direct inttoptr replaced by string global");
  }
  return ok;
}

bool testNarrowAddressPhiSelectMaterialization() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-narrow-address-phi-select", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x6300;
  constexpr uint64_t DataEnd = 0x6440;
  const char *phiString0 = "fortune: probabilities sum to %d%%!\n";
  const char *phiString1 =
      "fortune: no place to put residual probability (%d%%)\n";
  std::vector<uint8_t> segmentBytes(DataEnd - DataStart, 0);
  putString(segmentBytes, DataStart, 0x6340, phiString0);
  putString(segmentBytes, DataStart, 0x6368, phiString1);
  // Valid strings placed at addresses used only by numeric (arithmetic or
  // comparison) consumers: the narrow-address check must reject them.
  putString(segmentBytes, DataStart, 0x63a0, "arith string one");
  putString(segmentBytes, DataStart, 0x63c0, "arith string two");
  putString(segmentBytes, DataStart, 0x63e0, "cmp string one");
  putString(segmentBytes, DataStart, 0x6400, "cmp string two");
  const uint8_t nonStringBytes[4] = {0xff, 0xfe, 0xfd, 0xfc};
  putBytes(segmentBytes, DataStart, 0x6410,
           llvm::ArrayRef<uint8_t>(nonStringBytes, 4));

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *fprintfChk = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64, i64, i64}, /*isVarArg=*/true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::IRBuilder<> builder(context);
  auto emitFprintfCall = [&](llvm::BasicBlock *block, llvm::Value *arg) {
    builder.SetInsertPoint(block);
    return builder.CreateCall(fprintfChk,
                              {llvm::ConstantInt::get(i64, 0),
                               llvm::ConstantInt::get(i64, 2), arg});
  };

  // Positive 1: phi i32 -> zext i32 to i64 -> call argument.
  llvm::Function *phiFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_phi_fn", module);
  llvm::BasicBlock *phiEntry =
      llvm::BasicBlock::Create(context, "entry", phiFunction);
  llvm::BasicBlock *phiLeft =
      llvm::BasicBlock::Create(context, "left", phiFunction);
  llvm::BasicBlock *phiRight =
      llvm::BasicBlock::Create(context, "right", phiFunction);
  llvm::BasicBlock *phiJoin =
      llvm::BasicBlock::Create(context, "join", phiFunction);
  builder.SetInsertPoint(phiEntry);
  builder.CreateCondBr(phiFunction->getArg(0), phiLeft, phiRight);
  builder.SetInsertPoint(phiLeft);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiRight);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiJoin);
  llvm::PHINode *phi = builder.CreatePHI(i32, 2, "addr");
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6340), phiLeft);
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6368), phiRight);
  llvm::Value *widePhi = builder.CreateZExt(phi, i64, "wide");
  emitFprintfCall(phiJoin, widePhi);
  builder.CreateRetVoid();

  // Positive 2: select i32 -> zext i32 to i64 -> call argument.
  llvm::Function *selectFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_select_fn", module);
  llvm::BasicBlock *selectEntry =
      llvm::BasicBlock::Create(context, "entry", selectFunction);
  builder.SetInsertPoint(selectEntry);
  llvm::SelectInst *select = llvm::cast<llvm::SelectInst>(
      builder.CreateSelect(selectFunction->getArg(0),
                           llvm::ConstantInt::get(i32, 0x6340),
                           llvm::ConstantInt::get(i32, 0x6368), "addr"));
  llvm::Value *wideSelect = builder.CreateZExt(select, i64, "wide");
  emitFprintfCall(selectEntry, wideSelect);
  builder.CreateRetVoid();

  // Positive 3: direct zext i32 <const> to i64 -> call argument.
  llvm::Function *zextFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_zext_const_fn", module);
  llvm::BasicBlock *zextEntry =
      llvm::BasicBlock::Create(context, "entry", zextFunction);
  builder.SetInsertPoint(zextEntry);
  auto *zextConstant = new llvm::ZExtInst(
      llvm::ConstantInt::get(i32, 0x6340), i64, "wide", zextEntry);
  emitFprintfCall(zextEntry, zextConstant);
  builder.CreateRetVoid();

  // Positive 4 (mixed): only the C-string incoming edge is rewritten; the
  // non-string address edge stays numeric.
  llvm::Function *mixedFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_mixed_phi_fn", module);
  llvm::BasicBlock *mixedEntry =
      llvm::BasicBlock::Create(context, "entry", mixedFunction);
  llvm::BasicBlock *mixedLeft =
      llvm::BasicBlock::Create(context, "left", mixedFunction);
  llvm::BasicBlock *mixedRight =
      llvm::BasicBlock::Create(context, "right", mixedFunction);
  llvm::BasicBlock *mixedJoin =
      llvm::BasicBlock::Create(context, "join", mixedFunction);
  builder.SetInsertPoint(mixedEntry);
  builder.CreateCondBr(mixedFunction->getArg(0), mixedLeft, mixedRight);
  builder.SetInsertPoint(mixedLeft);
  builder.CreateBr(mixedJoin);
  builder.SetInsertPoint(mixedRight);
  builder.CreateBr(mixedJoin);
  builder.SetInsertPoint(mixedJoin);
  llvm::PHINode *mixedPhi = builder.CreatePHI(i32, 2, "addr");
  mixedPhi->addIncoming(llvm::ConstantInt::get(i32, 0x6340), mixedLeft);
  mixedPhi->addIncoming(llvm::ConstantInt::get(i32, 0x6410), mixedRight);
  llvm::Value *wideMixed = builder.CreateZExt(mixedPhi, i64, "wide");
  emitFprintfCall(mixedJoin, wideMixed);
  builder.CreateRetVoid();

  // Positive 4b (mixed select): only the C-string arm is rewritten; the
  // non-string arm stays numeric.
  llvm::Function *mixedSelectFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_mixed_select_fn", module);
  llvm::BasicBlock *mixedSelectEntry =
      llvm::BasicBlock::Create(context, "entry", mixedSelectFunction);
  builder.SetInsertPoint(mixedSelectEntry);
  llvm::SelectInst *mixedSelect = llvm::cast<llvm::SelectInst>(
      builder.CreateSelect(mixedSelectFunction->getArg(0),
                           llvm::ConstantInt::get(i32, 0x6340),
                           llvm::ConstantInt::get(i32, 0x6410), "addr"));
  llvm::Value *wideMixedSelect =
      builder.CreateZExt(mixedSelect, i64, "wide");
  emitFprintfCall(mixedSelectEntry, wideMixedSelect);
  builder.CreateRetVoid();

  // Negative 1: arithmetic use of a narrow phi must not be rewritten even
  // though its constants point at valid .rodata strings.
  llvm::Function *arithFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_arith_phi_fn", module);
  llvm::BasicBlock *arithEntry =
      llvm::BasicBlock::Create(context, "entry", arithFunction);
  llvm::BasicBlock *arithLeft =
      llvm::BasicBlock::Create(context, "left", arithFunction);
  llvm::BasicBlock *arithRight =
      llvm::BasicBlock::Create(context, "right", arithFunction);
  llvm::BasicBlock *arithJoin =
      llvm::BasicBlock::Create(context, "join", arithFunction);
  builder.SetInsertPoint(arithEntry);
  builder.CreateCondBr(arithFunction->getArg(0), arithLeft, arithRight);
  builder.SetInsertPoint(arithLeft);
  builder.CreateBr(arithJoin);
  builder.SetInsertPoint(arithRight);
  builder.CreateBr(arithJoin);
  builder.SetInsertPoint(arithJoin);
  llvm::PHINode *arithPhi = builder.CreatePHI(i32, 2, "arith.addr");
  arithPhi->addIncoming(llvm::ConstantInt::get(i32, 0x63a0), arithLeft);
  arithPhi->addIncoming(llvm::ConstantInt::get(i32, 0x63c0), arithRight);
  llvm::Value *arithSum =
      builder.CreateAdd(arithPhi, llvm::ConstantInt::get(i32, 1), "sum");
  llvm::Value *wideArith = builder.CreateZExt(arithSum, i64, "wide");
  emitFprintfCall(arithJoin, wideArith);
  builder.CreateRetVoid();

  // Negative 2: comparison use of a narrow select must not be rewritten.
  llvm::Function *compareFunction = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_cmp_select_fn", module);
  llvm::BasicBlock *compareEntry =
      llvm::BasicBlock::Create(context, "entry", compareFunction);
  builder.SetInsertPoint(compareEntry);
  llvm::SelectInst *compareSelect = llvm::cast<llvm::SelectInst>(
      builder.CreateSelect(compareFunction->getArg(0),
                           llvm::ConstantInt::get(i32, 0x63e0),
                           llvm::ConstantInt::get(i32, 0x6400), "cmp.addr"));
  llvm::Value *compared = builder.CreateICmpEQ(
      compareSelect, llvm::ConstantInt::get(i32, 0), "cmp");
  llvm::Value *wideCompare = builder.CreateZExt(compared, i64, "wide");
  emitFprintfCall(compareEntry, wideCompare);
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= checkStringGlobal(module, ".str.6340", phiString0);
  ok &= checkStringGlobal(module, ".str.6368", phiString1);
  ok &= expect(module.getNamedGlobal(".str.6410") == nullptr,
               "non-string narrow phi edge is not materialized");
  ok &= expect(module.getNamedGlobal(".str.63a0") == nullptr &&
                   module.getNamedGlobal(".str.63c0") == nullptr,
               "arithmetic narrow phi constants are not materialized");
  ok &= expect(module.getNamedGlobal(".str.63e0") == nullptr &&
                   module.getNamedGlobal(".str.6400") == nullptr,
               "comparison narrow select constants are not materialized");
  ok &= expect(summary.StringGlobalsCreated == 2,
               "narrow address materialization creates only two string globals");

  ok &= expect(phi->getIncomingValue(0) != nullptr &&
                   ptrToIntGlobal(phi->getIncomingValue(0), ".str.6340", 32) !=
                       nullptr,
               "narrow phi first incoming string materialized as i32 ptrtoint");
  ok &= expect(phi->getIncomingValue(1) != nullptr &&
                   ptrToIntGlobal(phi->getIncomingValue(1), ".str.6368", 32) !=
                       nullptr,
               "narrow phi second incoming string materialized as i32 ptrtoint");
  ok &= expect(ptrToIntGlobal(select->getTrueValue(), ".str.6340", 32) !=
                   nullptr,
               "narrow select true arm materialized as i32 ptrtoint");
  ok &= expect(ptrToIntGlobal(select->getFalseValue(), ".str.6368", 32) !=
                   nullptr,
               "narrow select false arm materialized as i32 ptrtoint");
  ok &= expect(ptrToIntGlobal(zextConstant->getOperand(0), ".str.6340", 32) !=
                   nullptr,
               "direct narrow zext constant materialized as i32 ptrtoint");
  ok &= expect(ptrToIntGlobal(mixedPhi->getIncomingValue(0), ".str.6340",
                              32) != nullptr,
               "mixed narrow phi string edge materialized");
  ok &= expect(isConstantIntValue(mixedPhi->getIncomingValue(1), 0x6410),
               "mixed narrow phi non-string edge preserved numeric");
  ok &= expect(
      ptrToIntGlobal(mixedSelect->getTrueValue(), ".str.6340", 32) != nullptr,
      "mixed narrow select string arm materialized");
  ok &= expect(isConstantIntValue(mixedSelect->getFalseValue(), 0x6410),
               "mixed narrow select non-string arm preserved numeric");
  ok &= expect(isConstantIntValue(arithPhi->getIncomingValue(0), 0x63a0) &&
                   isConstantIntValue(arithPhi->getIncomingValue(1), 0x63c0),
               "arithmetic narrow phi incoming constants untouched");
  ok &= expect(isConstantIntValue(compareSelect->getTrueValue(), 0x63e0) &&
                   isConstantIntValue(compareSelect->getFalseValue(), 0x6400),
               "comparison narrow select arms untouched");
  ok &= expect(
      llvm::dyn_cast<llvm::ZExtInst>(widePhi) != nullptr &&
          llvm::dyn_cast<llvm::ZExtInst>(wideSelect) != nullptr &&
          llvm::dyn_cast<llvm::ZExtInst>(wideArith) != nullptr,
      "narrow address values stay widened through zext instructions");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "narrow address module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testNarrowAddressClearsZExtNonNeg() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-narrow-address-nneg", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x6300;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  putString(segmentBytes, DataStart, 0x6340, "nneg string zero");
  putString(segmentBytes, DataStart, 0x6368, "nneg string one");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::IRBuilder<> builder(context);

  // Direct `zext nneg i32 <const> to i64`.
  llvm::Function *directFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "nneg_direct_zext_fn", module);
  llvm::BasicBlock *directEntry =
      llvm::BasicBlock::Create(context, "entry", directFn);
  auto *directZext = new llvm::ZExtInst(llvm::ConstantInt::get(i32, 0x6340),
                                        i64, "wide", directEntry);
  directZext->setNonNeg(true);
  builder.SetInsertPoint(directEntry);
  builder.CreateCall(sinkI64, {directZext});
  builder.CreateRetVoid();

  // `phi i32` narrowed edge rewritten -> downstream `zext nneg` cleared.
  llvm::Function *phiFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "nneg_phi_fn", module);
  llvm::BasicBlock *phiEntry =
      llvm::BasicBlock::Create(context, "entry", phiFn);
  llvm::BasicBlock *phiLeft =
      llvm::BasicBlock::Create(context, "left", phiFn);
  llvm::BasicBlock *phiRight =
      llvm::BasicBlock::Create(context, "right", phiFn);
  llvm::BasicBlock *phiJoin =
      llvm::BasicBlock::Create(context, "join", phiFn);
  builder.SetInsertPoint(phiEntry);
  builder.CreateCondBr(phiFn->getArg(0), phiLeft, phiRight);
  builder.SetInsertPoint(phiLeft);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiRight);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiJoin);
  llvm::PHINode *phi = builder.CreatePHI(i32, 2, "addr");
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6340), phiLeft);
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6368), phiRight);
  auto *widePhi = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(phi, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {widePhi});
  builder.CreateRetVoid();

  // `select nneg` incoming edge rewritten -> downstream `zext nneg` cleared.
  llvm::Function *selectFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "nneg_select_fn", module);
  llvm::BasicBlock *selectEntry =
      llvm::BasicBlock::Create(context, "entry", selectFn);
  builder.SetInsertPoint(selectEntry);
  llvm::SelectInst *select = llvm::cast<llvm::SelectInst>(
      builder.CreateSelect(selectFn->getArg(0),
                           llvm::ConstantInt::get(i32, 0x6340),
                           llvm::ConstantInt::get(i32, 0x6368), "addr"));
  auto *wideSelect = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(select, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {wideSelect});
  builder.CreateRetVoid();

  // Narrow PHI -> narrow select forwarding -> downstream `zext nneg` cleared.
  llvm::Function *forwardFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i1}, false),
      llvm::GlobalValue::InternalLinkage, "nneg_forward_fn", module);
  llvm::BasicBlock *forwardEntry =
      llvm::BasicBlock::Create(context, "entry", forwardFn);
  llvm::BasicBlock *forwardLeft =
      llvm::BasicBlock::Create(context, "left", forwardFn);
  llvm::BasicBlock *forwardRight =
      llvm::BasicBlock::Create(context, "right", forwardFn);
  llvm::BasicBlock *forwardJoin =
      llvm::BasicBlock::Create(context, "join", forwardFn);
  builder.SetInsertPoint(forwardEntry);
  builder.CreateCondBr(forwardFn->getArg(0), forwardLeft, forwardRight);
  builder.SetInsertPoint(forwardLeft);
  builder.CreateBr(forwardJoin);
  builder.SetInsertPoint(forwardRight);
  builder.CreateBr(forwardJoin);
  builder.SetInsertPoint(forwardJoin);
  llvm::PHINode *forwardPhi = builder.CreatePHI(i32, 2, "addr");
  forwardPhi->addIncoming(llvm::ConstantInt::get(i32, 0x6340), forwardLeft);
  forwardPhi->addIncoming(llvm::ConstantInt::get(i32, 0x6368), forwardRight);
  llvm::Value *forwardSelect = builder.CreateSelect(
      forwardFn->getArg(1), forwardPhi, forwardPhi, "forwarded");
  auto *wideForward = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(forwardSelect, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {wideForward});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.StringGlobalsCreated == 2,
               "nneg scenarios create exactly two string globals");
  ok &= expect(ptrToIntGlobal(directZext->getOperand(0), ".str.6340", 32) !=
                   nullptr,
               "direct narrow zext constant materialized");
  ok &= expect(!directZext->hasNonNeg(),
               "direct zext nneg flag cleared after operand rewrite");
  ok &= expect(ptrToIntGlobal(phi->getIncomingValue(0), ".str.6340", 32) !=
                   nullptr &&
                   ptrToIntGlobal(phi->getIncomingValue(1), ".str.6368", 32) !=
                       nullptr,
               "nneg phi incoming strings materialized");
  ok &= expect(!widePhi->hasNonNeg(),
               "phi downstream zext nneg flag cleared");
  ok &= expect(ptrToIntGlobal(select->getTrueValue(), ".str.6340", 32) !=
                   nullptr &&
                   ptrToIntGlobal(select->getFalseValue(), ".str.6368", 32) !=
                       nullptr,
               "nneg select arms materialized");
  ok &= expect(!wideSelect->hasNonNeg(),
               "select downstream zext nneg flag cleared");
  ok &= expect(ptrToIntGlobal(forwardPhi->getIncomingValue(0), ".str.6340",
                              32) != nullptr &&
                   ptrToIntGlobal(forwardPhi->getIncomingValue(1), ".str.6368",
                                  32) != nullptr,
               "forwarded narrow phi strings materialized");
  ok &= expect(!wideForward->hasNonNeg(),
               "forwarded narrow closure zext nneg flag cleared");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "nneg module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testNarrowAddressMultiUseRejectsMaterialization() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-narrow-address-multiuse", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x6300;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  putString(segmentBytes, DataStart, 0x6340, "multiuse string zero");
  putString(segmentBytes, DataStart, 0x6368, "multiuse string one");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::IRBuilder<> builder(context);

  // The same narrow phi feeds both a legal zext->call and an arithmetic add:
  // the mixed use must reject materialization globally.
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "multiuse_phi_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", function);
  builder.SetInsertPoint(entry);
  builder.CreateCondBr(function->getArg(0), left, right);
  builder.SetInsertPoint(left);
  builder.CreateBr(join);
  builder.SetInsertPoint(right);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  llvm::PHINode *phi = builder.CreatePHI(i32, 2, "addr");
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6340), left);
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6368), right);
  auto *widePhi = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(phi, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {widePhi});
  auto *sum = llvm::cast<llvm::Instruction>(
      builder.CreateAdd(phi, llvm::ConstantInt::get(i32, 1), "sum"));
  llvm::Value *wideSum = builder.CreateZExt(sum, i64, "wide.sum");
  builder.CreateCall(sinkI64, {wideSum});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.StringGlobalsCreated == 0,
               "multi-use narrow phi creates no string globals");
  ok &= expect(module.getNamedGlobal(".str.6340") == nullptr &&
                   module.getNamedGlobal(".str.6368") == nullptr,
               "multi-use narrow phi strings not materialized");
  ok &= expect(isConstantIntValue(phi->getIncomingValue(0), 0x6340) &&
                   isConstantIntValue(phi->getIncomingValue(1), 0x6368),
               "multi-use narrow phi incoming constants preserved");
  ok &= expect(widePhi->getOperand(0) == phi && sum->getOperand(0) == phi,
               "multi-use narrow phi uses remain attached to phi");
  ok &= expect(widePhi->hasNonNeg(),
               "unrewritten multi-use zext keeps its existing nneg flag");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "multi-use module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testNarrowAddressPhiCycles() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-narrow-address-phicycles", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x6300;
  std::vector<uint8_t> segmentBytes(0x140, 0);
  putString(segmentBytes, DataStart, 0x6340, "self-loop sink string");
  putString(segmentBytes, DataStart, 0x6368, "mutual-loop sink string");
  putString(segmentBytes, DataStart, 0x63a0, "self-loop no-sink string");
  putString(segmentBytes, DataStart, 0x63c0, "mutual-loop no-sink string");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::IRBuilder<> builder(context);

  // Self-loop phi with no sink: traversal must terminate and reject.
  llvm::Function *selfNoSinkFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "self_loop_no_sink_fn", module);
  llvm::BasicBlock *selfNoSinkEntry =
      llvm::BasicBlock::Create(context, "entry", selfNoSinkFn);
  llvm::BasicBlock *selfNoSinkLoop =
      llvm::BasicBlock::Create(context, "loop", selfNoSinkFn);
  llvm::BasicBlock *selfNoSinkExit =
      llvm::BasicBlock::Create(context, "exit", selfNoSinkFn);
  builder.SetInsertPoint(selfNoSinkEntry);
  builder.CreateBr(selfNoSinkLoop);
  builder.SetInsertPoint(selfNoSinkLoop);
  llvm::PHINode *selfNoSinkPhi = builder.CreatePHI(i32, 2, "addr");
  selfNoSinkPhi->addIncoming(llvm::ConstantInt::get(i32, 0x63a0),
                             selfNoSinkEntry);
  selfNoSinkPhi->addIncoming(selfNoSinkPhi, selfNoSinkLoop);
  builder.CreateCondBr(selfNoSinkFn->getArg(0), selfNoSinkLoop,
                       selfNoSinkExit);
  builder.SetInsertPoint(selfNoSinkExit);
  builder.CreateRetVoid();

  // Self-loop phi with a zext->call sink: traversal terminates and rewrites.
  llvm::Function *selfSinkFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "self_loop_sink_fn", module);
  llvm::BasicBlock *selfSinkEntry =
      llvm::BasicBlock::Create(context, "entry", selfSinkFn);
  llvm::BasicBlock *selfSinkLoop =
      llvm::BasicBlock::Create(context, "loop", selfSinkFn);
  llvm::BasicBlock *selfSinkExit =
      llvm::BasicBlock::Create(context, "exit", selfSinkFn);
  builder.SetInsertPoint(selfSinkEntry);
  builder.CreateBr(selfSinkLoop);
  builder.SetInsertPoint(selfSinkLoop);
  llvm::PHINode *selfSinkPhi = builder.CreatePHI(i32, 2, "addr");
  selfSinkPhi->addIncoming(llvm::ConstantInt::get(i32, 0x6340),
                           selfSinkEntry);
  selfSinkPhi->addIncoming(selfSinkPhi, selfSinkLoop);
  auto *selfSinkWide = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(selfSinkPhi, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {selfSinkWide});
  builder.CreateCondBr(selfSinkFn->getArg(0), selfSinkLoop, selfSinkExit);
  builder.SetInsertPoint(selfSinkExit);
  builder.CreateRetVoid();

  // Mutual-loop phis with no sink: traversal must terminate and reject.
  llvm::Function *mutualNoSinkFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "mutual_loop_no_sink_fn", module);
  llvm::BasicBlock *mutualNoSinkEntry =
      llvm::BasicBlock::Create(context, "entry", mutualNoSinkFn);
  llvm::BasicBlock *mutualNoSinkLeft =
      llvm::BasicBlock::Create(context, "left", mutualNoSinkFn);
  llvm::BasicBlock *mutualNoSinkRight =
      llvm::BasicBlock::Create(context, "right", mutualNoSinkFn);
  llvm::BasicBlock *mutualNoSinkExit =
      llvm::BasicBlock::Create(context, "exit", mutualNoSinkFn);
  builder.SetInsertPoint(mutualNoSinkEntry);
  builder.CreateBr(mutualNoSinkLeft);
  builder.SetInsertPoint(mutualNoSinkLeft);
  llvm::PHINode *mutualNoSinkA = builder.CreatePHI(i32, 2, "a");
  mutualNoSinkA->addIncoming(llvm::ConstantInt::get(i32, 0x63c0),
                             mutualNoSinkEntry);
  builder.CreateBr(mutualNoSinkRight);
  builder.SetInsertPoint(mutualNoSinkRight);
  llvm::PHINode *mutualNoSinkB = builder.CreatePHI(i32, 1, "b");
  mutualNoSinkB->addIncoming(mutualNoSinkA, mutualNoSinkLeft);
  mutualNoSinkA->addIncoming(mutualNoSinkB, mutualNoSinkRight);
  builder.CreateCondBr(mutualNoSinkFn->getArg(0), mutualNoSinkLeft,
                       mutualNoSinkExit);
  builder.SetInsertPoint(mutualNoSinkExit);
  builder.CreateRetVoid();

  // Mutual-loop phis with a zext->call sink: traversal terminates and rewrites.
  llvm::Function *mutualSinkFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "mutual_loop_sink_fn", module);
  llvm::BasicBlock *mutualSinkEntry =
      llvm::BasicBlock::Create(context, "entry", mutualSinkFn);
  llvm::BasicBlock *mutualSinkLeft =
      llvm::BasicBlock::Create(context, "left", mutualSinkFn);
  llvm::BasicBlock *mutualSinkRight =
      llvm::BasicBlock::Create(context, "right", mutualSinkFn);
  llvm::BasicBlock *mutualSinkExit =
      llvm::BasicBlock::Create(context, "exit", mutualSinkFn);
  builder.SetInsertPoint(mutualSinkEntry);
  builder.CreateBr(mutualSinkLeft);
  builder.SetInsertPoint(mutualSinkLeft);
  llvm::PHINode *mutualSinkA = builder.CreatePHI(i32, 2, "a");
  mutualSinkA->addIncoming(llvm::ConstantInt::get(i32, 0x6368),
                           mutualSinkEntry);
  builder.CreateBr(mutualSinkRight);
  builder.SetInsertPoint(mutualSinkRight);
  llvm::PHINode *mutualSinkB = builder.CreatePHI(i32, 1, "b");
  mutualSinkB->addIncoming(mutualSinkA, mutualSinkLeft);
  mutualSinkA->addIncoming(mutualSinkB, mutualSinkRight);
  auto *mutualSinkWide = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(mutualSinkB, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {mutualSinkWide});
  builder.CreateCondBr(mutualSinkFn->getArg(0), mutualSinkLeft,
                       mutualSinkExit);
  builder.SetInsertPoint(mutualSinkExit);
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.StringGlobalsCreated == 2,
               "phi cycle test creates only the two sink strings");
  ok &= expect(module.getNamedGlobal(".str.63a0") == nullptr,
               "self-loop phi without sink rejected");
  ok &= expect(module.getNamedGlobal(".str.63c0") == nullptr,
               "mutual-loop phi without sink rejected");
  ok &= expect(isConstantIntValue(selfNoSinkPhi->getIncomingValue(0),
                                  0x63a0) &&
                   selfNoSinkPhi->getIncomingValue(1) == selfNoSinkPhi,
               "self-loop no-sink phi preserved");
  ok &= expect(isConstantIntValue(mutualNoSinkA->getIncomingValue(0),
                                  0x63c0) &&
                   mutualNoSinkA->getIncomingValue(1) == mutualNoSinkB,
               "mutual-loop no-sink phis preserved");
  ok &= expect(ptrToIntGlobal(selfSinkPhi->getIncomingValue(0), ".str.6340",
                              32) != nullptr &&
                   selfSinkPhi->getIncomingValue(1) == selfSinkPhi,
               "self-loop with sink phi rewritten and cycle preserved");
  ok &= expect(ptrToIntGlobal(mutualSinkA->getIncomingValue(0), ".str.6368",
                              32) != nullptr &&
                   mutualSinkA->getIncomingValue(1) == mutualSinkB,
               "mutual-loop with sink phi rewritten and cycle preserved");
  ok &= expect(!selfSinkWide->hasNonNeg(),
               "self-loop downstream zext nneg flag cleared");
  ok &= expect(!mutualSinkWide->hasNonNeg(),
               "mutual-loop downstream zext nneg flag cleared");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "phi cycle module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testNarrowAddressRejectsNonZeroAddressSpace() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-narrow-address-addrspace", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x6300;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  putString(segmentBytes, DataStart, 0x6340, "as1 narrow phi string zero");
  putString(segmentBytes, DataStart, 0x6368, "as1 narrow phi string one");
  putString(segmentBytes, DataStart, 0x63a0, "as1 direct inttoptr string");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrAs1 = llvm::PointerType::get(context, 1);
  llvm::Function *sinkAs1 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrAs1}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_as1", module);
  llvm::IRBuilder<> builder(context);

  // Narrow phi feeding `inttoptr i32 ... to ptr addrspace(1)`.
  llvm::Function *phiFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "as1_narrow_phi_fn", module);
  llvm::BasicBlock *phiEntry =
      llvm::BasicBlock::Create(context, "entry", phiFn);
  llvm::BasicBlock *phiLeft =
      llvm::BasicBlock::Create(context, "left", phiFn);
  llvm::BasicBlock *phiRight =
      llvm::BasicBlock::Create(context, "right", phiFn);
  llvm::BasicBlock *phiJoin =
      llvm::BasicBlock::Create(context, "join", phiFn);
  builder.SetInsertPoint(phiEntry);
  builder.CreateCondBr(phiFn->getArg(0), phiLeft, phiRight);
  builder.SetInsertPoint(phiLeft);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiRight);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiJoin);
  llvm::PHINode *phi = builder.CreatePHI(i32, 2, "addr");
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6340), phiLeft);
  phi->addIncoming(llvm::ConstantInt::get(i32, 0x6368), phiRight);
  auto *phiAs1 = new llvm::IntToPtrInst(phi, ptrAs1, "itp.as1", phiJoin);
  builder.CreateCall(sinkAs1, {phiAs1});
  builder.CreateRetVoid();

  // Wide path: `zext i32 <const> to i64` feeding `inttoptr ... to AS1`.
  llvm::Function *zextFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "as1_wide_zext_fn", module);
  llvm::BasicBlock *zextEntry =
      llvm::BasicBlock::Create(context, "entry", zextFn);
  auto *wideZext = new llvm::ZExtInst(llvm::ConstantInt::get(i32, 0x6368),
                                      i64, "wide", zextEntry);
  auto *wideAs1 =
      new llvm::IntToPtrInst(wideZext, ptrAs1, "itp.as1", zextEntry);
  builder.SetInsertPoint(zextEntry);
  builder.CreateCall(sinkAs1, {wideAs1});
  builder.CreateRetVoid();

  // Direct `inttoptr i32 <const> to ptr addrspace(1)`.
  llvm::Function *directFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "as1_direct_inttoptr_fn", module);
  llvm::BasicBlock *directEntry =
      llvm::BasicBlock::Create(context, "entry", directFn);
  auto *directAs1 = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i32, 0x63a0), ptrAs1, "itp.as1", directEntry);
  builder.SetInsertPoint(directEntry);
  builder.CreateCall(sinkAs1, {directAs1});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.StringGlobalsCreated == 0 &&
                   summary.IntToPtrRewritten == 0,
               "non-zero address space inttoptr creates no rewrite");
  ok &= expect(module.getNamedGlobal(".str.6340") == nullptr &&
                   module.getNamedGlobal(".str.6368") == nullptr &&
                   module.getNamedGlobal(".str.63a0") == nullptr,
               "non-zero address space strings not materialized");
  ok &= expect(isConstantIntValue(phi->getIncomingValue(0), 0x6340) &&
                   isConstantIntValue(phi->getIncomingValue(1), 0x6368),
               "narrow phi incoming constants preserved for AS1 inttoptr");
  ok &= expect(isConstantIntValue(wideZext->getOperand(0), 0x6368),
               "wide zext operand preserved for AS1 inttoptr");
  ok &= expect(isConstantIntValue(directAs1->getOperand(0), 0x63a0),
               "direct AS1 inttoptr operand preserved");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "addrspace module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testPipelineIntegration() {
  bool ok = true;
  NativeConfig defaultConfig = defaultNativeConfig(NativePipelineInput::Binary);
  size_t rodataIndex = defaultConfig.Pipeline.size();
  size_t finalCleanupIndex = defaultConfig.Pipeline.size();
  size_t postPeepholeIndex = defaultConfig.Pipeline.size();
  for (size_t index = 0; index < defaultConfig.Pipeline.size(); ++index) {
    const NativeStageConfig &stage = defaultConfig.Pipeline[index];
    if (stage.Kind == NativeStageKind::RodataMaterialize) {
      rodataIndex = index;
      ok &= expect(stage.Name == "rodata-materialize",
                   "default rodata stage name");
      ok &= expect(stage.RodataMaterialize.Enable &&
                       stage.RodataMaterialize.MaterializeStrings &&
                       stage.RodataMaterialize.MaterializeDirectData &&
                       stage.RodataMaterialize.MaterializeVTables,
                   "default rodata stage options enabled");
    } else if (stage.Kind == NativeStageKind::FinalCleanup) {
      finalCleanupIndex = index;
    } else if (stage.Kind == NativeStageKind::PostRewritePeephole) {
      postPeepholeIndex = index;
    }
  }
  ok &= expect(rodataIndex < finalCleanupIndex,
               "rodata-materialize precedes final-cleanup by default");
  ok &= expect(postPeepholeIndex < rodataIndex,
               "rodata-materialize follows post-rewrite-peephole by default");

  std::string error;
  auto parsed = parseNativeConfig(
      R"({"schema_version": 1, "pipeline": [{"stage": "rodata-materialize", "options": {"enable": false, "materialize_strings": true, "materialize_direct_data": false}}]})",
      "/tmp/rodata-materialize.json", NativePipelineInput::Binary, error);
  ok &= expect(parsed.has_value(),
               "rodata-materialize config parses: " + error);
  if (parsed.has_value()) {
    ok &= expect(parsed->Pipeline.size() == 1 &&
                     parsed->Pipeline[0].Kind ==
                         NativeStageKind::RodataMaterialize,
                 "parsed stage kind is rodata-materialize");
    ok &= expect(!parsed->Pipeline[0].RodataMaterialize.Enable &&
                     parsed->Pipeline[0].RodataMaterialize.MaterializeStrings &&
                     !parsed->Pipeline[0].RodataMaterialize
                          .MaterializeDirectData &&
                     parsed->Pipeline[0].RodataMaterialize.MaterializeVTables,
                 "parsed rodata-materialize options");
  }
  std::string vtablesDisabledError;
  auto vtablesDisabled = parseNativeConfig(
      R"({"schema_version": 1, "pipeline": [{"stage": "rodata-materialize", "options": {"materialize_vtables": false}}]})",
      "/tmp/rodata-vtables-disabled.json", NativePipelineInput::Binary,
      vtablesDisabledError);
  ok &= expect(vtablesDisabled.has_value() &&
                   !vtablesDisabled->Pipeline[0]
                        .RodataMaterialize.MaterializeVTables,
               "materialize_vtables=false parses: " +
                   vtablesDisabledError);
  if (vtablesDisabled.has_value()) {
    std::string serialized;
    llvm::raw_string_ostream serializedStream(serialized);
    printNativeConfig(*vtablesDisabled, serializedStream);
    serializedStream.flush();
    std::string roundtripError;
    auto roundtripped = parseNativeConfig(
        serialized, "/tmp/rodata-vtables-roundtrip.json",
        NativePipelineInput::Binary, roundtripError);
    ok &= expect(serialized.find("\"materialize_vtables\"") !=
                     std::string::npos,
                 "materialize_vtables serialized");
    ok &= expect(roundtripped.has_value() &&
                     !roundtripped->Pipeline[0]
                          .RodataMaterialize.MaterializeVTables,
                 "materialize_vtables=false roundtrips: " +
                     roundtripError);
  }

  // End-to-end stage wiring through NativePipelineContext::AddressResolver.
  llvm::LLVMContext context;
  llvm::Module module("rodata-materialize-pipeline", context);
  module.setDataLayout("e-p:64:64");
  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  std::vector<uint8_t> bytes(0x20, 0);
  putString(bytes, 0x5000, 0x5000, "pipeline");
  resolver.addReadOnlyMemorySegment(0x5000, bytes);
  resolver.addImmutableDataRange(0x5000, 0x20);

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "pipeline_fn", module);
  llvm::IRBuilder<> builder(context);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", function));
  builder.CreateCall(sink, {llvm::ConstantInt::get(i64, 0x5000)});
  builder.CreateRetVoid();

  NativeConfig config;
  NativeStageConfig stage;
  stage.Kind = NativeStageKind::RodataMaterialize;
  stage.Name = "rodata-materialize";
  config.Pipeline.push_back(stage);
  NativePipelineContext pipelineContext{module, config};
  pipelineContext.AddressResolver = &resolver;
  std::string pipelineError;
  ok &= expect(runNativePipeline(pipelineContext, pipelineError),
               "pipeline runs rodata-materialize: " + pipelineError);
  ok &= checkStringGlobal(module, ".str.5000", "pipeline");
  llvm::CallInst *call = findCall(function, "sink_i64");
  ok &= expect(call != nullptr &&
                   ptrToIntGlobal(call->getArgOperand(0), ".str.5000", 64) !=
                       nullptr,
               "pipeline stage rewrites call argument");

  // Pipeline stage forwards MaterializeVTables from the stage config.
  NativeAddressResolver vtableResolver;
  vtableResolver.setPointerByteSize(8);
  addVTableGroup(
      vtableResolver, 0x7000, 3,
      {makeVTableSubTable(0x7000, 0x7000, {}, 0, 0, "", false, {})});
  llvm::LLVMContext vtableContext;
  auto buildVTableModule = [&](const char *name, llvm::StoreInst *&store) {
    auto vtableModule = std::make_unique<llvm::Module>(name, vtableContext);
    vtableModule->setDataLayout("e-p:64:64");
    llvm::Type *i64 = llvm::Type::getInt64Ty(vtableContext);
    llvm::Type *ptrTy = llvm::PointerType::get(vtableContext, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(vtableContext);
    llvm::Function *vtableFunction = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {ptrTy}, false),
        llvm::GlobalValue::InternalLinkage, "pipeline_vtable_fn",
        *vtableModule);
    llvm::IRBuilder<> vtableBuilder(llvm::BasicBlock::Create(
        vtableContext, "entry", vtableFunction));
    store = vtableBuilder.CreateStore(llvm::ConstantInt::get(i64, 0x7010),
                                      vtableFunction->getArg(0));
    vtableBuilder.CreateRetVoid();
    return vtableModule;
  };
  auto runVTablePipeline = [&](llvm::Module &vtableModule,
                               bool materializeVTables,
                               llvm::StoreInst *store) {
    NativeConfig vtableConfig;
    NativeStageConfig vtableStage;
    vtableStage.Kind = NativeStageKind::RodataMaterialize;
    vtableStage.Name = "rodata-materialize";
    vtableStage.RodataMaterialize.MaterializeVTables = materializeVTables;
    vtableConfig.Pipeline.push_back(vtableStage);
    NativePipelineContext vtablePipelineContext{vtableModule, vtableConfig};
    vtablePipelineContext.AddressResolver = &vtableResolver;
    std::string vtablePipelineError;
    ok &= expect(runNativePipeline(vtablePipelineContext,
                                   vtablePipelineError),
                 "pipeline runs vtable rodata stage");
    if (materializeVTables) {
      ok &= expect(vtableModule.getNamedGlobal("notdec.vtable.7000") !=
                       nullptr &&
                       isPtrToIntVTableAddressPoint(
                           store->getValueOperand(), "notdec.vtable.7000", 2,
                           3, 64),
                   "pipeline stage materializes vtable by default");
    } else {
      ok &= expect(vtableModule.getNamedGlobal("notdec.vtable.7000") ==
                       nullptr &&
                       isConstantIntValue(store->getValueOperand(), 0x7010),
                   "pipeline stage honors materialize_vtables=false");
    }
    ok &= verifyModuleOk(vtableModule, "pipeline vtable module");
  };
  llvm::StoreInst *enabledStore = nullptr;
  auto enabledVTableModule =
      buildVTableModule("pipeline-vtable-on", enabledStore);
  runVTablePipeline(*enabledVTableModule, true, enabledStore);
  llvm::StoreInst *disabledStore = nullptr;
  auto disabledVTableModule =
      buildVTableModule("pipeline-vtable-off", disabledStore);
  runVTablePipeline(*disabledVTableModule, false, disabledStore);
  return ok;
}

bool testSharedEmptyCStringCallArgument() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-shared-empty-string", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x6000;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  // "(%s)\n%%\n" occupies 0x6010..0x6017 with its NUL terminator at 0x6018.
  putString(segmentBytes, DataStart, 0x6010, "(%s)\n%%\n");
  // Trailing NUL at 0x602a is only used as a store value.
  putString(segmentBytes, DataStart, 0x6020, "store-tail");
  // Trailing NUL at 0x6036 is only used as an i32 call argument.
  putString(segmentBytes, DataStart, 0x6030, "narrow");
  // 0x6000 (segment start) and 0x6040.. are zero padding / zero data.

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *setlocale = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64, i64}, false),
      llvm::GlobalValue::ExternalLinkage, "setlocale", module);
  llvm::Function *sinkI32 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i32}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i32", module);
  auto *storage = new llvm::GlobalVariable(
      module, i64, /*isConstant=*/false,
      llvm::GlobalValue::InternalLinkage, llvm::ConstantInt::get(i64, 0),
      "storage");
  llvm::IRBuilder<> builder(context);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "empty_call_caller", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", caller));
  // Positive: trailing NUL immediately after a printable .rodata string.
  builder.CreateCall(setlocale, {llvm::ConstantInt::get(i64, 6),
                                 llvm::ConstantInt::get(i64, 0x6018)});
  // Negative 1a: aligned zero padding (va and va - 1 are both NUL).
  builder.CreateCall(setlocale, {llvm::ConstantInt::get(i64, 6),
                                 llvm::ConstantInt::get(i64, 0x6040)});
  // Negative 1b: segment-start NUL (va - 1 is outside the read-only segment).
  builder.CreateCall(setlocale, {llvm::ConstantInt::get(i64, 6),
                                 llvm::ConstantInt::get(i64, 0x6000)});
  // Negative 2: store value is not a CallBase argument position.
  builder.CreateStore(llvm::ConstantInt::get(i64, 0x602a), storage);
  builder.CreateRetVoid();

  llvm::Function *narrowCaller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "empty_narrow_caller", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", narrowCaller));
  // Negative 3: width is not pointer width (i32 on a 64-bit target).
  builder.CreateCall(sinkI32,
                     {llvm::ConstantInt::get(i32, 0x6036)});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.StringGlobalsCreated == 1,
               "only the shared trailing-NUL string creates a global");
  ok &= expect(summary.CallArgumentStringsRewritten == 1,
               "only the shared trailing-NUL call argument is rewritten");
  ok &= expect(summary.OtherOperandStringsRewritten == 0,
               "no non-call operand strings rewritten");
  llvm::GlobalVariable *emptyGlobal = module.getNamedGlobal(".str.6018");
  ok &= expect(emptyGlobal != nullptr,
               "shared trailing-NUL string global exists");
  if (emptyGlobal != nullptr) {
    ok &= expect(emptyGlobal->isConstant(), "empty string global is constant");
    ok &= expect(emptyGlobal->hasPrivateLinkage(),
                 "empty string global is private");
    ok &= expect(emptyGlobal->hasGlobalUnnamedAddr(),
                 "empty string global is unnamed_addr");
    ok &= expect(emptyGlobal->getAlign() == llvm::Align(1),
                 "empty string global alignment is 1");
    llvm::Constant *initializer = emptyGlobal->getInitializer();
    llvm::Type *initializerType = initializer->getType();
    ok &= expect(initializerType->isArrayTy() &&
                     initializerType->getArrayNumElements() == 1 &&
                     initializerType->getArrayElementType()->isIntegerTy(8),
                 "empty string global has type [1 x i8]");
    // ConstantDataArray::getString canonicalizes an all-zero single-NUL array
    // to ConstantAggregateZero, which still prints as an all-zero [1 x i8].
    ok &= expect(initializer->isNullValue(),
                 "empty string initializer is a single NUL byte");
  }

  auto calls = findCalls(caller, "setlocale");
  ok &= expect(calls.size() == 3, "setlocale caller has three calls");
  if (calls.size() == 3) {
    ok &= expect(ptrToIntGlobal(calls[0]->getArgOperand(1), ".str.6018", 64) !=
                     nullptr,
                 "shared trailing-NUL call argument materialized");
    ok &= expect(isConstantIntValue(calls[1]->getArgOperand(1), 0x6040),
                 "zero-padding call argument untouched");
    ok &= expect(isConstantIntValue(calls[2]->getArgOperand(1), 0x6000),
                 "segment-start NUL call argument untouched");
  }
  ok &= expect(module.getNamedGlobal(".str.6040") == nullptr,
               "zero-padding region not materialized as empty string");
  ok &= expect(module.getNamedGlobal(".str.6000") == nullptr,
               "segment-start NUL not materialized as empty string");
  ok &= expect(module.getNamedGlobal(".str.602a") == nullptr,
               "tail NUL used only by a store not materialized");
  ok &= expect(module.getNamedGlobal(".str.6036") == nullptr,
               "narrow i32 call argument not materialized");

  llvm::StoreInst *store = nullptr;
  for (llvm::Instruction &instruction : llvm::instructions(caller)) {
    if (auto *candidate = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      store = candidate;
    }
  }
  ok &= expect(store != nullptr &&
                   isConstantIntValue(store->getValueOperand(), 0x602a),
               "store value tail NUL left as integer constant");

  llvm::CallInst *narrowCall = findCall(narrowCaller, "sink_i32");
  ok &= expect(narrowCall != nullptr &&
                   isConstantIntValue(narrowCall->getArgOperand(0), 0x6036),
               "narrow i32 call argument left as integer constant");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "shared empty string module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testSharedEmptyCStringBoundaryRejections() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-shared-empty-string-negatives", context);
  module.setDataLayout("e-p:64:64");

  // Two adjacent but independent read-only segments: segment A ends at 0x7010
  // with printable 'A' at 0x700f, and segment B starts at 0x7010 with NUL.
  // They must not be paired across the segment boundary.
  std::vector<uint8_t> segmentA(0x10, 0);
  segmentA[0x0f] = 'A';
  std::vector<uint8_t> segmentB(0x10, 0);
  // Non-printable bytes immediately before NUL at 0x8001 (0x01) and 0x8003
  // (0x80).
  std::vector<uint8_t> nonPrintable(0x20, 0);
  nonPrintable[0] = 0x01;
  nonPrintable[2] = 0x80;
  // A genuine shared trailing NUL ("phi-ret" ends at 0x9007) that should only
  // be materialized in call-argument positions, never in a PHI or return.
  std::vector<uint8_t> validShared(0x10, 0);
  putString(validShared, 0x9000, 0x9000, "phi-ret");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(0x7000, segmentA);
  resolver.addReadOnlyMemorySegment(0x7010, segmentB);
  resolver.addReadOnlyMemorySegment(0x8000, nonPrintable);
  resolver.addReadOnlyMemorySegment(0x9000, validShared);
  resolver.addImmutableDataRange(0x7000, 0x10);
  resolver.addImmutableDataRange(0x7010, 0x10);
  resolver.addImmutableDataRange(0x8000, 0x20);
  resolver.addImmutableDataRange(0x9000, 0x10);

  ok &= expect(resolver.isImmutableDataAddress(0x700f),
               "segment A tail byte is immutable data");
  ok &= expect(resolver.isImmutableDataAddress(0x7010),
               "segment B head byte is immutable data");
  auto pair = resolver.readImmutableDataPrefix(0x700f, 2);
  ok &= expect(pair.has_value() && pair->size() == 1,
               "2-byte read stops at the adjacent segment boundary");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::IRBuilder<> builder(context);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "boundary_caller", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", caller));
  // Cross-segment pair: 0x700f is printable 'A', 0x7010 is NUL.
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x7010)});
  // Previous byte is non-printable control byte 0x01.
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x8001)});
  // Previous byte is non-printable byte 0x80.
  builder.CreateCall(sinkI64, {llvm::ConstantInt::get(i64, 0x8003)});
  builder.CreateRetVoid();

  llvm::Function *phiCaller = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "empty_phi_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", phiCaller);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", phiCaller);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", phiCaller);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", phiCaller);
  builder.SetInsertPoint(entry);
  builder.CreateCondBr(phiCaller->getArg(0), left, right);
  builder.SetInsertPoint(left);
  builder.CreateBr(merge);
  builder.SetInsertPoint(right);
  builder.CreateBr(merge);
  builder.SetInsertPoint(merge);
  llvm::PHINode *phi = builder.CreatePHI(i64, 2, "shared_empty");
  phi->addIncoming(llvm::ConstantInt::get(i64, 0x9007), left);
  phi->addIncoming(llvm::ConstantInt::get(i64, 0x9007), right);
  builder.CreateRet(phi);

  llvm::Function *returnCaller = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "empty_return_caller", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", returnCaller));
  builder.CreateRet(llvm::ConstantInt::get(i64, 0x9007));

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.StringGlobalsCreated == 0,
               "none of the rejected shared empty strings creates a global");
  ok &= expect(summary.CallArgumentStringsRewritten == 0,
               "no rejected call argument is rewritten");
  ok &= expect(summary.OtherOperandStringsRewritten == 0,
               "no PHI or return operand is rewritten");

  auto calls = findCalls(caller, "sink_i64");
  ok &= expect(calls.size() == 3, "boundary caller has three calls");
  if (calls.size() == 3) {
    ok &= expect(isConstantIntValue(calls[0]->getArgOperand(0), 0x7010),
                 "cross-segment shared empty string argument untouched");
    ok &= expect(isConstantIntValue(calls[1]->getArgOperand(0), 0x8001),
                 "0x01-preceded NUL call argument untouched");
    ok &= expect(isConstantIntValue(calls[2]->getArgOperand(0), 0x8003),
                 "0x80-preceded NUL call argument untouched");
  }
  ok &= expect(module.getNamedGlobal(".str.7010") == nullptr,
               "cross-segment pair not materialized as empty string");
  ok &= expect(module.getNamedGlobal(".str.8001") == nullptr,
               "0x01-preceded NUL not materialized as empty string");
  ok &= expect(module.getNamedGlobal(".str.8003") == nullptr,
               "0x80-preceded NUL not materialized as empty string");
  ok &= expect(module.getNamedGlobal(".str.9007") == nullptr,
               "shared empty string in PHI/return not materialized");
  ok &= expect(phi->getNumIncomingValues() == 2 &&
                   isConstantIntValue(phi->getIncomingValue(0), 0x9007) &&
                   isConstantIntValue(phi->getIncomingValue(1), 0x9007),
               "PHI shared empty string incoming values remain constants");
  auto *ret =
      llvm::cast<llvm::ReturnInst>(returnCaller->back().getTerminator());
  ok &= expect(ret->getReturnValue() != nullptr &&
                   isConstantIntValue(ret->getReturnValue(), 0x9007),
               "return shared empty string remains an integer constant");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "shared empty string negative module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

// Materialized globals must follow module/instruction discovery order rather
// than pointer-keyed container order (which depends on allocator/ASLR).
bool testDeterministicMaterializationOrder() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-materialize-order", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x5000;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  putString(segmentBytes, DataStart, 0x5010, "first");
  putString(segmentBytes, DataStart, 0x5020, "second");
  putString(segmentBytes, DataStart, 0x5030, "third");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::IRBuilder<> builder(context);
  auto makeCaller = [&](const char *name, std::initializer_list<uint64_t> vas) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    builder.SetInsertPoint(entry);
    for (uint64_t va : vas) {
      builder.CreateCall(sink, {llvm::ConstantInt::get(i64, va)});
    }
    builder.CreateRetVoid();
    return function;
  };

  // Create fn_b before fn_a so allocation/pointer order differs from module
  // order after splicing fn_a before fn_b; scanning must follow module order.
  llvm::Function *fnB = makeCaller("order_caller_b", {0x5030});
  llvm::Function *fnA = makeCaller("order_caller_a", {0x5010, 0x5020});
  module.getFunctionList().splice(fnB->getIterator(),
                                  module.getFunctionList(),
                                  fnA->getIterator());

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  std::vector<std::string> names;
  for (llvm::GlobalVariable &global : module.globals()) {
    if (global.getName().starts_with(".str.")) {
      names.push_back(global.getName().str());
    }
  }
  const std::vector<std::string> expected{".str.5010", ".str.5020",
                                           ".str.5030"};
  ok &= expect(summary.StringGlobalsCreated == 3,
               "deterministic order test created unexpected globals");
  ok &= expect(names == expected,
               "materialized global declaration order is not module order");
  ok &= checkStringGlobal(module, ".str.5010", "first");
  ok &= checkStringGlobal(module, ".str.5020", "second");
  ok &= checkStringGlobal(module, ".str.5030", "third");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed, "deterministic order module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

// A shared ConstantExpr inttoptr used by multiple instructions across
// functions must be replaced at every use site with the same materialized
// global, without duplicate globals, and in deterministic discovery order.
bool testSharedConstantExprMultipleUsesDeterministic() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("rodata-ce-shared-multiuse", context);
  module.setDataLayout("e-p:64:64");

  constexpr uint64_t DataStart = 0x5000;
  std::vector<uint8_t> segmentBytes(0x100, 0);
  const uint8_t firstBytes[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  const uint8_t secondBytes[8] = {9, 10, 11, 12, 13, 14, 15, 16};
  putBytes(segmentBytes, DataStart, 0x50a0,
           llvm::ArrayRef<uint8_t>(firstBytes, 8));
  putBytes(segmentBytes, DataStart, 0x50c0,
           llvm::ArrayRef<uint8_t>(secondBytes, 8));

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  resolver.addReadOnlyMemorySegment(DataStart, segmentBytes);
  resolver.addImmutableDataRange(DataStart, segmentBytes.size());

  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  // Allocate second before first so pointer order does not match IR use order.
  llvm::Constant *secondExpr = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(i64, 0x50c0), ptrTy);
  llvm::Constant *firstExpr = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(i64, 0x50a0), ptrTy);
  llvm::IRBuilder<> builder(context);

  auto makeLoader = [&](const char *name) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    builder.SetInsertPoint(entry);
    return std::make_pair(function, entry);
  };

  auto [fnB, entryB] = makeLoader("shared_expr_loader_b");
  builder.SetInsertPoint(entryB);
  llvm::Value *b1 = builder.CreateLoad(i32, firstExpr);
  builder.CreateCall(sink, {builder.CreateZExt(b1, i64, "b1.wide")});
  llvm::Value *b2 = builder.CreateLoad(i64, secondExpr);
  builder.CreateCall(sink, {b2});
  builder.CreateRetVoid();

  auto [fnA, entryA] = makeLoader("shared_expr_loader_a");
  builder.SetInsertPoint(entryA);
  llvm::Value *a1 = builder.CreateLoad(i32, firstExpr);
  builder.CreateCall(sink, {builder.CreateZExt(a1, i64, "a1.wide")});
  llvm::Value *a2 = builder.CreateLoad(i64, firstExpr);
  builder.CreateCall(sink, {a2});
  llvm::Value *a3 = builder.CreateLoad(i32, secondExpr);
  builder.CreateCall(sink, {builder.CreateZExt(a3, i64, "a3.wide")});
  builder.CreateRetVoid();

  // Put fnA before fnB in module order; discovery must follow module order,
  // not the order in which the ConstantExpr objects were allocated.
  module.getFunctionList().splice(fnB->getIterator(),
                                  module.getFunctionList(),
                                  fnA->getIterator());

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  llvm::GlobalVariable *firstGlobal =
      module.getNamedGlobal("__notdec_rodata_50a0");
  llvm::GlobalVariable *secondGlobal =
      module.getNamedGlobal("__notdec_rodata_50c0");
  std::vector<std::string> rodataNames;
  for (llvm::GlobalVariable &global : module.globals()) {
    if (global.getName().starts_with("__notdec_rodata_")) {
      rodataNames.push_back(global.getName().str());
    }
  }
  const std::vector<std::string> expectedNames{"__notdec_rodata_50a0",
                                               "__notdec_rodata_50c0"};
  ok &= expect(firstGlobal != nullptr && secondGlobal != nullptr,
               "shared ConstantExpr data globals exist");
  ok &= expect(rodataNames == expectedNames,
               "shared ConstantExpr globals are in discovery order");
  ok &= expect(summary.ConstantExprIntToPtrRewritten == 2 &&
                   summary.DataGlobalsCreated == 2 &&
                   summary.DataGlobalsUpgraded == 0,
               "shared ConstantExpr materialized once per address");
  ok &= expect(firstExpr->use_empty() && secondExpr->use_empty(),
               "all shared ConstantExpr use sites were replaced");

  auto checkLoads = [&](llvm::Function *function,
                        std::initializer_list<llvm::GlobalVariable *> expected) {
    std::vector<llvm::LoadInst *> loads;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        loads.push_back(load);
      }
    }
    bool matches = loads.size() == expected.size() &&
                   firstGlobal != nullptr && secondGlobal != nullptr;
    size_t index = 0;
    for (llvm::GlobalVariable *global : expected) {
      if (index < loads.size()) {
        matches &= loads[index]->getPointerOperand() == global;
      }
      ++index;
    }
    return matches;
  };
  ok &= expect(checkLoads(fnA, {firstGlobal, firstGlobal, secondGlobal}),
               "fnA shared ConstantExpr loads use materialized globals");
  ok &= expect(checkLoads(fnB, {firstGlobal, secondGlobal}),
               "fnB shared ConstantExpr loads use materialized globals");

  std::string verifyMessage;
  llvm::raw_string_ostream verifyStream(verifyMessage);
  bool verifyFailed = llvm::verifyModule(module, &verifyStream);
  verifyStream.flush();
  ok &= expect(!verifyFailed,
               "shared ConstantExpr multi-use module verifies");
  if (verifyFailed) {
    std::cerr << verifyMessage << '\n';
  }
  return ok;
}

bool testVTableSingleInheritancePrimary() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-single-primary", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  constexpr uint64_t kHeader = 0x7000;
  addVTableGroup(
      resolver, kHeader, 4,
      {makeVTableSubTable(
          kHeader, kHeader, {}, 0, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0x1000,
                          "FUN_1"),
           makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0x1010,
                          "FUN_2")})});
  ok &= expect(resolver.cxxVTableGroups().size() == 1,
               "single primary vtable group stored");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  for (const char *name : {"FUN_1", "FUN_2"}) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, false),
        llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    builder.CreateRetVoid();
  }
  llvm::Function *primary = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "primary", module);
  primary->getArg(0)->setName("this");
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", primary));
  llvm::StoreInst *store = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x7010), primary->getArg(0));
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 1,
               "single primary creates one vtable global");
  ok &= expect(summary.VTableAddressPointsRewritten == 1,
               "single primary rewrites one address point");

  llvm::GlobalVariable *global =
      module.getNamedGlobal("notdec.vtable.7000");
  ok &= expect(global != nullptr, "notdec.vtable.7000 exists");
  if (global != nullptr) {
    ok &= expect(global->isConstant(), "vtable global is constant");
    ok &= expect(global->hasInternalLinkage(),
                 "vtable global is internal linkage");
    ok &= expect(global->getAlign() == llvm::Align(8),
                 "vtable global alignment is pointer size");
    auto *structTy =
        llvm::dyn_cast<llvm::StructType>(global->getValueType());
    ok &= expect(structTy != nullptr && structTy->getNumElements() == 1,
                 "vtable global type is a single-element struct");
    if (structTy != nullptr && structTy->getNumElements() == 1) {
      auto *arrayTy =
          llvm::dyn_cast<llvm::ArrayType>(structTy->getElementType(0));
      ok &= expect(arrayTy != nullptr &&
                       arrayTy->getElementType()->isPointerTy() &&
                       arrayTy->getNumElements() == 4,
                   "vtable global type is { [4 x ptr] }");
    }
    llvm::ConstantArray *words = getVTableWords(global);
    ok &= expect(words != nullptr && words->getNumOperands() == 4,
                 "vtable initializer has 4 words");
    if (words != nullptr && words->getNumOperands() == 4) {
      ok &= expect(
          llvm::isa<llvm::ConstantPointerNull>(words->getOperand(0)),
          "offset-to-top zero is null");
      ok &= expect(
          llvm::isa<llvm::ConstantPointerNull>(words->getOperand(1)),
          "typeinfo absent is null");
      ok &= expect(words->getOperand(2) == module.getFunction("FUN_1"),
                   "slot 0 points to FUN_1");
      ok &= expect(words->getOperand(3) == module.getFunction("FUN_2"),
                   "slot 1 points to FUN_2");
    }
  }
  ok &= expect(isPtrToIntVTableAddressPoint(store->getValueOperand(),
                                            "notdec.vtable.7000", 2, 4, 64),
               "store promoted to ptrtoint address point GEP");

  std::string ir;
  llvm::raw_string_ostream irStream(ir);
  module.print(irStream, nullptr);
  irStream.flush();
  const std::string expectedStore =
      "store i64 ptrtoint (ptr getelementptr inbounds ({ [4 x ptr] }, ptr "
      "@notdec.vtable.7000, i32 0, i32 0, i64 2) to i64), ptr %this";
  ok &= expect(ir.find(expectedStore) != std::string::npos,
               "emitted store matches Itanium vtable address point form");
  ok &= verifyModuleOk(module, "single primary vtable module");
  return ok;
}

bool testVTableMultipleInheritanceSameGroup() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-multiple-inheritance", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  constexpr uint64_t kHeader = 0x8000;
  addVTableGroup(
      resolver, kHeader, 7,
      {makeVTableSubTable(
           kHeader, 0x8000, {}, 0, 0, "", false,
           {makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0x1000,
                           "FUN_A"),
            makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0x1010,
                           "FUN_B")}),
       makeVTableSubTable(
           kHeader, 0x8020, {}, -16, 0, "", false,
           {makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0x1020,
                           "FUN_C")})});
  ok &= expect(resolver.cxxVTableGroups().size() == 1,
               "multi-inheritance vtable group stored as one group");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  for (const char *name : {"FUN_A", "FUN_B", "FUN_C"}) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, false),
        llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    builder.CreateRetVoid();
  }
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "multi", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::StoreInst *primaryStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x8010), function->getArg(0));
  llvm::StoreInst *secondaryStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x8030), function->getArg(0));
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 1,
               "primary and secondary share one vtable global");
  ok &= expect(summary.VTableAddressPointsRewritten == 2,
               "primary and secondary address points both rewritten");
  ok &= expect(module.getNamedGlobal("notdec.vtable.8000") != nullptr,
               "notdec.vtable.8000 exists");
  ok &= expect(isPtrToIntVTableAddressPoint(primaryStore->getValueOperand(),
                                            "notdec.vtable.8000", 2, 7, 64),
               "primary address point uses word index 2");
  ok &= expect(isPtrToIntVTableAddressPoint(
                   secondaryStore->getValueOperand(),
                   "notdec.vtable.8000", 6, 7, 64),
               "secondary address point uses word index 6");
  llvm::ConstantArray *words =
      getVTableWords(module.getNamedGlobal("notdec.vtable.8000"));
  ok &= expect(words != nullptr && words->getNumOperands() == 7,
               "multi-inheritance vtable has 7 words");
  if (words != nullptr && words->getNumOperands() == 7) {
    ok &= expect(words->getOperand(2) == module.getFunction("FUN_A") &&
                     words->getOperand(3) == module.getFunction("FUN_B") &&
                     words->getOperand(6) == module.getFunction("FUN_C"),
                 "multi-inheritance slots point to primary/secondary funcs");
    ok &= expect(isIntToPtrWord(words->getOperand(4), -16),
                 "secondary offset-to-top is inttoptr -16");
  }
  ok &= verifyModuleOk(module, "multiple inheritance vtable module");
  return ok;
}

bool testVTableLeadingOffsetsRttiAndPureVirtual() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-leading-rtti-pure", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  constexpr uint64_t kHeader = 0x9000;
  addVTableGroup(
      resolver, kHeader, 6,
      {makeVTableSubTable(
          kHeader, 0x9010, {-8, 16}, 0, 0x9500, "", true,
          {makeVTableSlot(CxxVTableSlotTargetKind::PureVirtual),
           makeVTableSlot(CxxVTableSlotTargetKind::ExternalFunction, 0,
                          "ext_vararg_fn")})});
  ok &= expect(resolver.cxxVTableGroups().size() == 1,
               "virtual-inheritance vtable group stored");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "leading", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::StoreInst *store = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x9020), function->getArg(0));
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 1,
               "leading offsets create one vtable global");
  ok &= expect(summary.VTableAddressPointsRewritten == 1,
               "leading offsets rewrite one address point");
  llvm::GlobalVariable *global =
      module.getNamedGlobal("notdec.vtable.9000");
  llvm::ConstantArray *words = getVTableWords(global);
  ok &= expect(words != nullptr && words->getNumOperands() == 6,
               "virtual-inheritance vtable has 6 words");
  if (words != nullptr && words->getNumOperands() == 6) {
    ok &= expect(isIntToPtrWord(words->getOperand(0), -8) &&
                     isIntToPtrWord(words->getOperand(1), 16),
                 "leading offset words materialized in order");
    ok &= expect(
        llvm::isa<llvm::ConstantPointerNull>(words->getOperand(2)),
        "zero offset-to-top materialized as null");
    llvm::GlobalVariable *rtti =
        module.getNamedGlobal("notdec.rtti.9500");
    ok &= expect(rtti != nullptr && words->getOperand(3) == rtti,
                 "anonymous RTTI marker reused in typeinfo slot");
    if (rtti != nullptr) {
      auto *rttiArrayTy =
          llvm::dyn_cast<llvm::ArrayType>(rtti->getValueType());
      ok &= expect(rtti->isConstant() && rtti->hasInternalLinkage() &&
                       rttiArrayTy != nullptr &&
                       rttiArrayTy->getNumElements() == 1 &&
                       rttiArrayTy->getElementType()->isPointerTy() &&
                       llvm::isa<llvm::ConstantAggregateZero>(
                           rtti->getInitializer()),
                   "RTTI marker is internal constant [1 x ptr] zeroinit");
    }
    llvm::Function *pureVirtual =
        module.getFunction("__cxa_pure_virtual");
    ok &= expect(pureVirtual != nullptr && pureVirtual->isDeclaration() &&
                     pureVirtual->getReturnType()->isVoidTy() &&
                     !pureVirtual->isVarArg() &&
                     words->getOperand(4) == pureVirtual,
                 "pure virtual slot declares __cxa_pure_virtual");
    llvm::Function *external = module.getFunction("ext_vararg_fn");
    ok &= expect(external != nullptr && external->isDeclaration() &&
                     external->getReturnType()->isVoidTy() &&
                     external->isVarArg() &&
                     words->getOperand(5) == external,
                 "external vtable slot declares vararg function");
  }
  ok &= expect(isPtrToIntVTableAddressPoint(store->getValueOperand(),
                                            "notdec.vtable.9000", 4, 6, 64),
               "virtual-inheritance address point uses word index 4");
  ok &= verifyModuleOk(module, "leading/RTTI/pure virtual vtable module");
  return ok;
}

bool testVTableExternalRttiAndConflictFallback() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-external-rtti", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  addVTableGroup(
      resolver, 0xa000, 3,
      {makeVTableSubTable(0xa000, 0xa000, {}, 0, 0xa100, "_ZTI3Foo", true,
                          {})});
  addVTableGroup(
      resolver, 0xb000, 3,
      {makeVTableSubTable(0xb000, 0xb000, {}, 0, 0xb500, "_ZTI3Bad", true,
                          {})});
  ok &= expect(resolver.cxxVTableGroups().size() == 2,
               "external RTTI vtable groups stored");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *conflict = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, false),
      llvm::GlobalValue::InternalLinkage, "_ZTI3Bad", module);
  llvm::IRBuilder<> conflictBuilder(
      llvm::BasicBlock::Create(context, "entry", conflict));
  conflictBuilder.CreateRetVoid();
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "rtti_refs", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::StoreInst *firstStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0xa010), function->getArg(0));
  llvm::StoreInst *secondStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0xb010), function->getArg(0));
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 2,
               "external RTTI groups create two vtable globals");
  ok &= expect(summary.VTableAddressPointsRewritten == 2,
               "external RTTI groups rewrite two address points");
  ok &= expect(isPtrToIntVTableAddressPoint(firstStore->getValueOperand(),
                                            "notdec.vtable.a000", 2, 3, 64) &&
                   isPtrToIntVTableAddressPoint(
                       secondStore->getValueOperand(),
                       "notdec.vtable.b000", 2, 3, 64),
               "external RTTI address points promoted");
  llvm::ConstantArray *firstWords =
      getVTableWords(module.getNamedGlobal("notdec.vtable.a000"));
  ok &= expect(firstWords != nullptr &&
                   firstWords->getNumOperands() == 3,
               "external RTTI vtable has 3 words");
  if (firstWords != nullptr && firstWords->getNumOperands() == 3) {
    llvm::GlobalVariable *typeInfo = module.getNamedGlobal("_ZTI3Foo");
    ok &= expect(typeInfo != nullptr && typeInfo->isDeclaration() &&
                     typeInfo->isConstant() &&
                     typeInfo->hasExternalLinkage() &&
                     typeInfo->getValueType()->isPointerTy() &&
                     firstWords->getOperand(1) == typeInfo,
                 "_ZTI3Foo external constant ptr declaration reused");
  }
  llvm::GlobalVariable *fallbackRtti =
      module.getNamedGlobal("notdec.rtti.b500");
  llvm::ConstantArray *secondWords =
      getVTableWords(module.getNamedGlobal("notdec.vtable.b000"));
  ok &= expect(fallbackRtti != nullptr &&
                   module.getNamedGlobal("_ZTI3Bad") == nullptr &&
                   module.getFunction("_ZTI3Bad") != nullptr,
               "non-global typeinfo symbol conflict avoided");
  ok &= expect(secondWords != nullptr &&
                   secondWords->getNumOperands() == 3 &&
                   secondWords->getOperand(1) == fallbackRtti,
               "conflicting typeinfo symbol falls back to notdec.rtti marker");
  ok &= verifyModuleOk(module, "external RTTI/conflict vtable module");
  return ok;
}

bool testVTableIntToPtrAndConstantExprReplacement() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-inttoptr", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  addVTableGroup(
      resolver, 0xc000, 3,
      {makeVTableSubTable(
          0xc000, 0xc000, {}, 0, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction,
                          0x1000, "FUN_D")})});
  ok &= expect(resolver.cxxVTableGroups().size() == 1,
               "inttoptr vtable group stored");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *target = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, false),
      llvm::GlobalValue::InternalLinkage, "FUN_D", module);
  llvm::IRBuilder<> targetBuilder(
      llvm::BasicBlock::Create(context, "entry", target));
  targetBuilder.CreateRetVoid();

  llvm::Function *instructionFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "inttoptr_fn", module);
  llvm::BasicBlock *instructionEntry =
      llvm::BasicBlock::Create(context, "entry", instructionFn);
  llvm::IRBuilder<> instructionBuilder(instructionEntry);
  auto *pointer = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0xc010), ptrTy, "ap", instructionEntry);
  llvm::StoreInst *instructionStore =
      instructionBuilder.CreateStore(pointer, instructionFn->getArg(0));
  instructionBuilder.CreateRetVoid();

  llvm::Function *expressionFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "constexpr_fn", module);
  llvm::IRBuilder<> expressionBuilder(
      llvm::BasicBlock::Create(context, "entry", expressionFn));
  llvm::Constant *expression = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(i64, 0xc010), ptrTy);
  llvm::StoreInst *expressionStore =
      expressionBuilder.CreateStore(expression, expressionFn->getArg(0));
  expressionBuilder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 1,
               "inttoptr vtable creates one global");
  ok &= expect(summary.IntToPtrRewritten == 1,
               "inttoptr instruction counted");
  ok &= expect(summary.ConstantExprIntToPtrRewritten == 1,
               "constantexpr inttoptr counted");
  ok &= expect(summary.VTableAddressPointsRewritten == 2,
               "inttoptr and constantexpr rewrites counted as vtable refs");
  ok &= expect(matchesVTableAddressPointGEP(
                   instructionStore->getValueOperand(),
                   "notdec.vtable.c000", 2, 3),
               "inttoptr instruction replaced with address point GEP");
  ok &= expect(matchesVTableAddressPointGEP(
                   expressionStore->getValueOperand(),
                   "notdec.vtable.c000", 2, 3),
               "ConstantExpr inttoptr replaced with address point GEP");
  for (llvm::Function &function : module) {
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      ok &= expect(llvm::dyn_cast<llvm::IntToPtrInst>(&instruction) == nullptr,
                   "no IntToPtrInst remains after vtable replacement");
    }
  }
  ok &= verifyModuleOk(module, "inttoptr vtable module");
  return ok;
}

bool testVTableSelectPhiCallArgAndZExtNonNeg() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-operand-rewrites", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  addVTableGroup(
      resolver, 0xd000, 3,
      {makeVTableSubTable(
          0xd000, 0xd000, {}, 0, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x1234)})});
  ok &= expect(resolver.cxxVTableGroups().size() == 1,
               "operand rewrite vtable group stored");

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::IRBuilder<> builder(context);

  llvm::Function *selectFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "select_fn", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selectFn));
  llvm::SelectInst *select = llvm::cast<llvm::SelectInst>(
      builder.CreateSelect(selectFn->getArg(0),
                           llvm::ConstantInt::get(i64, 0xd010),
                           selectFn->getArg(1), "addr"));
  builder.CreateCall(sink, {select});
  builder.CreateRetVoid();

  llvm::Function *phiFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "phi_fn", module);
  llvm::BasicBlock *phiEntry =
      llvm::BasicBlock::Create(context, "entry", phiFn);
  llvm::BasicBlock *phiLeft =
      llvm::BasicBlock::Create(context, "left", phiFn);
  llvm::BasicBlock *phiRight =
      llvm::BasicBlock::Create(context, "right", phiFn);
  llvm::BasicBlock *phiJoin =
      llvm::BasicBlock::Create(context, "join", phiFn);
  builder.SetInsertPoint(phiEntry);
  builder.CreateCondBr(phiFn->getArg(0), phiLeft, phiRight);
  builder.SetInsertPoint(phiLeft);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiRight);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiJoin);
  llvm::PHINode *phi = builder.CreatePHI(i64, 2, "addr");
  phi->addIncoming(llvm::ConstantInt::get(i64, 0xd010), phiLeft);
  phi->addIncoming(phiFn->getArg(1), phiRight);
  builder.CreateCall(sink, {phi});
  builder.CreateRetVoid();

  llvm::Function *callFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, false),
      llvm::GlobalValue::InternalLinkage, "call_fn", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", callFn));
  llvm::CallInst *call = builder.CreateCall(
      sink, {llvm::ConstantInt::get(i64, 0xd010)});
  builder.CreateRetVoid();

  llvm::Function *retFn = llvm::Function::Create(
      llvm::FunctionType::get(i64, false),
      llvm::GlobalValue::InternalLinkage, "ret_fn", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", retFn));
  llvm::ReturnInst *ret = builder.CreateRet(
      llvm::ConstantInt::get(i64, 0xd010));

  llvm::Function *directNarrowFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, false),
      llvm::GlobalValue::InternalLinkage, "direct_narrow_fn", module);
  llvm::BasicBlock *directEntry =
      llvm::BasicBlock::Create(context, "entry", directNarrowFn);
  auto *directZext = new llvm::ZExtInst(
      llvm::ConstantInt::get(i32, 0xd010), i64, "wide", directEntry);
  directZext->setNonNeg(true);
  builder.SetInsertPoint(directEntry);
  builder.CreateCall(sink, {directZext});
  builder.CreateRetVoid();

  llvm::Function *narrowSelectFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_select_fn", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", narrowSelectFn));
  llvm::SelectInst *narrowSelect = llvm::cast<llvm::SelectInst>(
      builder.CreateSelect(narrowSelectFn->getArg(0),
                           llvm::ConstantInt::get(i32, 0xd010),
                           llvm::ConstantInt::get(i32, 0), "narrow_addr"));
  auto *wideSelect = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(narrowSelect, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sink, {wideSelect});
  builder.CreateRetVoid();

  llvm::Function *narrowPhiFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i32}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_phi_fn", module);
  llvm::BasicBlock *narrowPhiEntry =
      llvm::BasicBlock::Create(context, "entry", narrowPhiFn);
  llvm::BasicBlock *narrowPhiLeft =
      llvm::BasicBlock::Create(context, "left", narrowPhiFn);
  llvm::BasicBlock *narrowPhiRight =
      llvm::BasicBlock::Create(context, "right", narrowPhiFn);
  llvm::BasicBlock *narrowPhiJoin =
      llvm::BasicBlock::Create(context, "join", narrowPhiFn);
  builder.SetInsertPoint(narrowPhiEntry);
  builder.CreateCondBr(narrowPhiFn->getArg(0), narrowPhiLeft, narrowPhiRight);
  builder.SetInsertPoint(narrowPhiLeft);
  builder.CreateBr(narrowPhiJoin);
  builder.SetInsertPoint(narrowPhiRight);
  builder.CreateBr(narrowPhiJoin);
  builder.SetInsertPoint(narrowPhiJoin);
  llvm::PHINode *narrowPhi = builder.CreatePHI(i32, 2, "narrow_addr");
  narrowPhi->addIncoming(llvm::ConstantInt::get(i32, 0xd010), narrowPhiLeft);
  narrowPhi->addIncoming(narrowPhiFn->getArg(1), narrowPhiRight);
  auto *widePhi = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(narrowPhi, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sink, {widePhi});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 1,
               "operand rewrites create one vtable global");
  ok &= expect(summary.VTableAddressPointsRewritten == 7,
               "seven vtable operand references rewritten");
  ok &= expect(isPtrToIntVTableAddressPoint(select->getTrueValue(),
                                            "notdec.vtable.d000", 2, 3, 64),
               "select arm rewritten to vtable address point");
  ok &= expect(isPtrToIntVTableAddressPoint(phi->getIncomingValue(0),
                                            "notdec.vtable.d000", 2, 3, 64),
               "phi incoming rewritten to vtable address point");
  ok &= expect(isPtrToIntVTableAddressPoint(call->getArgOperand(0),
                                            "notdec.vtable.d000", 2, 3, 64),
               "call argument rewritten to vtable address point");
  ok &= expect(isPtrToIntVTableAddressPoint(ret->getReturnValue(),
                                            "notdec.vtable.d000", 2, 3, 64),
               "return value rewritten to vtable address point");
  ok &= expect(isPtrToIntVTableAddressPoint(directZext->getOperand(0),
                                            "notdec.vtable.d000", 2, 3, 32),
               "narrow zext operand rewritten to vtable address point");
  ok &= expect(!directZext->hasNonNeg(),
               "direct narrow zext nneg flag cleared");
  ok &= expect(isPtrToIntVTableAddressPoint(narrowSelect->getTrueValue(),
                                            "notdec.vtable.d000", 2, 3, 32),
               "narrow select arm rewritten to vtable address point");
  ok &= expect(!wideSelect->hasNonNeg(),
               "narrow select downstream zext nneg flag cleared");
  ok &= expect(isPtrToIntVTableAddressPoint(narrowPhi->getIncomingValue(0),
                                            "notdec.vtable.d000", 2, 3, 32),
               "narrow phi incoming rewritten to vtable address point");
  ok &= expect(!widePhi->hasNonNeg(),
               "narrow phi downstream zext nneg flag cleared");
  ok &= verifyModuleOk(module, "operand rewrite vtable module");
  return ok;
}

bool testVTableMaterializeDisabled() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-disabled", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  std::vector<uint8_t> bytes(0x40, 0);
  putString(bytes, 0x5000, 0x5000, "disabled vtable string");
  resolver.addReadOnlyMemorySegment(0x5000, bytes);
  resolver.addImmutableDataRange(0x5000, bytes.size());
  addVTableGroup(
      resolver, 0xe000, 3,
      {makeVTableSubTable(0xe000, 0xe000, {}, 0, 0, "", false, {})});
  ok &= expect(resolver.cxxVTableGroups().size() == 1,
               "disabled vtable group stored");

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "disabled_fn", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::StoreInst *store = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0xe010), function->getArg(0));
  llvm::StoreInst *stringStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x5000), function->getArg(0));
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  options.MaterializeVTables = false;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 0 &&
                   summary.VTableAddressPointsRewritten == 0,
               "disabled vtable materialization reports zero counts");
  ok &= expect(module.getNamedGlobal("notdec.vtable.e000") == nullptr,
               "disabled vtable materialization creates no global");
  ok &= expect(isConstantIntValue(store->getValueOperand(), 0xe010),
               "disabled vtable store stays constant int");
  ok &= expect(checkStringGlobal(module, ".str.5000",
                                 "disabled vtable string") &&
                   ptrToIntGlobal(stringStore->getValueOperand(),
                                  ".str.5000", 64) != nullptr,
               "string materialization still applies when vtables are disabled");
  ok &= verifyModuleOk(module, "disabled vtable module");
  return ok;
}

bool testVTableInvalidGroupsFailClosed() {
  bool ok = true;
  auto checkRejected = [&](CxxVTableGroupEntry group,
                           const std::string &label) {
    NativeAddressResolver resolver;
    resolver.setPointerByteSize(8);
    resolver.addCxxVTableGroup(std::move(group));
    ok &= expect(resolver.cxxVTableGroups().size() == 1,
                 label + " group stored");
    if (resolver.cxxVTableGroups().empty()) {
      return;
    }
    llvm::LLVMContext context;
    llvm::Module module("vtable-rejected-" + label, context);
    module.setDataLayout("e-p:64:64");
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(context);
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {ptrTy}, false),
        llvm::GlobalValue::InternalLinkage, "rejected_fn", module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::StoreInst *store = builder.CreateStore(
        llvm::ConstantInt::get(i64, 0x7010), function->getArg(0));
    builder.CreateRetVoid();

    NativeRodataMaterializeOptions options;
    options.Resolver = &resolver;
    NativeRodataMaterializeSummary summary =
        runNativeRodataMaterialize(module, options);
    ok &= expect(summary.VTableGlobalsCreated == 0 &&
                     summary.VTableAddressPointsRewritten == 0,
                 label + " reports zero vtable materialization");
    ok &= expect(module.getNamedGlobal("notdec.vtable.7000") == nullptr,
                 label + " creates no vtable global");
    ok &= expect(isConstantIntValue(store->getValueOperand(), 0x7010),
                 label + " leaves store constant untouched");
    ok &= verifyModuleOk(module, label + " vtable module");
  };

  auto makeGroup = [](uint64_t totalWordCount,
                      std::vector<CxxVTableSubTableEntry> subTables) {
    CxxVTableGroupEntry group;
    group.HeaderAddress = 0x7000;
    group.TotalWordCount = totalWordCount;
    group.SubTables = std::move(subTables);
    return group;
  };

  checkRejected(makeGroup(0, {makeVTableSubTable(
                                 0x7000, 0x7000, {}, 0, 0, "", false, {})}),
                "zero total word count");
  checkRejected(makeGroup(5000, {makeVTableSubTable(
                                     0x7000, 0x7000, {}, 0, 0, "", false, {})}),
                "total word count over 4096");
  checkRejected(makeGroup(2, {makeVTableSubTable(
                                 0x7000, 0x7000, {}, 0, 0, "", false, {})}),
                "address point word index out of range");
  CxxVTableSubTableEntry badSlotSubTable = makeVTableSubTable(
      0x7000, 0x7000, {}, 0, 0, "", false,
      {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x1234)});
  badSlotSubTable.Slots[0].Index = 5;
  checkRejected(makeGroup(4, {std::move(badSlotSubTable)}),
                "slot word index out of range");
  return ok;
}

bool testVTablePrintableBytesPriority() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-printable-priority", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  constexpr uint64_t DataStart = 0x7000;
  std::vector<uint8_t> bytes(0x40, 0);
  putString(bytes, DataStart, 0x7000, "HDR");
  const uint8_t printableAddressPoint[8] = {0x41, 0x41, 0x41, 0,
                                            0,    0,    0,    0};
  putBytes(bytes, DataStart, 0x7010,
           llvm::ArrayRef<uint8_t>(printableAddressPoint, 8));
  resolver.addReadOnlyMemorySegment(DataStart, bytes);
  resolver.addImmutableDataRange(DataStart, bytes.size());
  addVTableGroup(
      resolver, 0x7000, 4,
      {makeVTableSubTable(
          0x7000, 0x7000, {}, 0, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x414141),
           makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x424242)})});

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sinkPtr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_ptr", module);
  llvm::IRBuilder<> builder(context);

  llvm::Function *storeApFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "store_ap", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", storeApFn));
  llvm::StoreInst *apStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x7010), storeApFn->getArg(0));
  builder.CreateRetVoid();

  llvm::Function *storeHeaderFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "store_header", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", storeHeaderFn));
  llvm::StoreInst *headerStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x7000), storeHeaderFn->getArg(0));
  builder.CreateRetVoid();

  llvm::Function *intToPtrApFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "inttoptr_ap", module);
  llvm::BasicBlock *intToPtrApEntry =
      llvm::BasicBlock::Create(context, "entry", intToPtrApFn);
  auto *intToPtrAp = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x7010), ptrTy, "ap", intToPtrApEntry);
  builder.SetInsertPoint(intToPtrApEntry);
  builder.CreateCall(sinkPtr, {intToPtrAp});
  builder.CreateRetVoid();

  llvm::Function *intToPtrHeaderFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "inttoptr_header", module);
  llvm::BasicBlock *intToPtrHeaderEntry =
      llvm::BasicBlock::Create(context, "entry", intToPtrHeaderFn);
  auto *intToPtrHeader = new llvm::IntToPtrInst(
      llvm::ConstantInt::get(i64, 0x7000), ptrTy, "hdr", intToPtrHeaderEntry);
  builder.SetInsertPoint(intToPtrHeaderEntry);
  builder.CreateCall(sinkPtr, {intToPtrHeader});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.VTableGlobalsCreated == 1,
               "printable vtable bytes still create one vtable global");
  ok &= expect(summary.VTableAddressPointsRewritten == 2,
               "store and inttoptr address points prefer vtable");
  ok &= expect(summary.IntToPtrRewritten == 1,
               "only the address point inttoptr is rewritten");
  ok &= expect(summary.StringGlobalsCreated == 0 &&
                   summary.DataGlobalsCreated == 0,
               "vtable bytes are never materialized as string/data");
  ok &= expect(module.getNamedGlobal(".str.7010") == nullptr &&
                   module.getNamedGlobal(".str.7000") == nullptr &&
                   module.getNamedGlobal("__notdec_rodata_7010") == nullptr &&
                   module.getNamedGlobal("__notdec_rodata_7000") == nullptr,
               "no competing string/data globals for vtable addresses");
  ok &= expect(isPtrToIntVTableAddressPoint(apStore->getValueOperand(),
                                            "notdec.vtable.7000", 2, 4, 64),
               "store i64 address point is a vtable GEP despite printable bytes");
  ok &= expect(isConstantIntValue(headerStore->getValueOperand(), 0x7000),
               "non-address-point vtable header store stays constant");
  llvm::CallInst *apCall = findCall(intToPtrApFn, "sink_ptr");
  ok &= expect(apCall != nullptr &&
                   matchesVTableAddressPointGEP(apCall->getArgOperand(0),
                                                "notdec.vtable.7000", 2, 4),
               "inttoptr address point prefers vtable GEP");
  llvm::CallInst *headerCall = findCall(intToPtrHeaderFn, "sink_ptr");
  ok &= expect(headerCall != nullptr &&
                   llvm::isa<llvm::IntToPtrInst>(
                       headerCall->getArgOperand(0)),
               "inttoptr vtable header is not materialized as string/data");
  ok &= verifyModuleOk(module, "printable vtable priority module");
  return ok;
}

bool testVTable64BitSelectPhiAddressContext() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-select-phi-context", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  addVTableGroup(
      resolver, 0xd000, 3,
      {makeVTableSubTable(
          0xd000, 0xd000, {}, 0, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x1234)})});

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::Function *sinkPtr = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_ptr", module);
  llvm::IRBuilder<> builder(context);

  // Negative 64-bit selects and PHIs feeding add/sub/icmp must stay numeric.
  llvm::Function *selAddFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "select_add", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selAddFn));
  llvm::SelectInst *selAdd = llvm::cast<llvm::SelectInst>(builder.CreateSelect(
      selAddFn->getArg(0), llvm::ConstantInt::get(i64, 0xd010),
      selAddFn->getArg(1), "sel"));
  builder.CreateCall(
      sinkI64,
      {builder.CreateAdd(selAdd, llvm::ConstantInt::get(i64, 8), "sum")});
  builder.CreateRetVoid();

  llvm::Function *selSubFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "select_sub", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selSubFn));
  llvm::SelectInst *selSub = llvm::cast<llvm::SelectInst>(builder.CreateSelect(
      selSubFn->getArg(0), llvm::ConstantInt::get(i64, 0xd010),
      selSubFn->getArg(1), "sel"));
  builder.CreateCall(
      sinkI64,
      {builder.CreateSub(selSub, llvm::ConstantInt::get(i64, 8), "diff")});
  builder.CreateRetVoid();

  llvm::Function *selCmpFn = llvm::Function::Create(
      llvm::FunctionType::get(i1, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "select_cmp", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selCmpFn));
  llvm::SelectInst *selCmp = llvm::cast<llvm::SelectInst>(builder.CreateSelect(
      selCmpFn->getArg(0), llvm::ConstantInt::get(i64, 0xd010),
      selCmpFn->getArg(1), "sel"));
  builder.CreateRet(
      builder.CreateICmpEQ(selCmp, llvm::ConstantInt::get(i64, 0), "cmp"));

  auto createNegativePhi = [&](const char *name,
                               int operation) -> llvm::PHINode * {
    llvm::Function *fn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {i1, i64}, false),
        llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", fn);
    llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", fn);
    llvm::BasicBlock *right = llvm::BasicBlock::Create(context, "right", fn);
    llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", fn);
    builder.SetInsertPoint(entry);
    builder.CreateCondBr(fn->getArg(0), left, right);
    builder.SetInsertPoint(left);
    builder.CreateBr(join);
    builder.SetInsertPoint(right);
    builder.CreateBr(join);
    builder.SetInsertPoint(join);
    llvm::PHINode *phi = builder.CreatePHI(i64, 2, "phi");
    phi->addIncoming(llvm::ConstantInt::get(i64, 0xd010), left);
    phi->addIncoming(fn->getArg(1), right);
    llvm::Value *result = nullptr;
    if (operation == 0) {
      result = builder.CreateAdd(phi, llvm::ConstantInt::get(i64, 8), "sum");
    } else if (operation == 1) {
      result = builder.CreateSub(phi, llvm::ConstantInt::get(i64, 8), "diff");
    } else {
      llvm::Value *cmp =
          builder.CreateICmpEQ(phi, llvm::ConstantInt::get(i64, 0), "cmp");
      result = builder.CreateZExt(cmp, i64, "cmp.wide");
    }
    builder.CreateCall(sinkI64, {result});
    builder.CreateRetVoid();
    return phi;
  };
  llvm::PHINode *phiAdd = createNegativePhi("phi_add", 0);
  llvm::PHINode *phiSub = createNegativePhi("phi_sub", 1);
  llvm::PHINode *phiCmp = createNegativePhi("phi_cmp", 2);

  llvm::Function *narrowCmpFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i32}, false),
      llvm::GlobalValue::InternalLinkage, "narrow_select_add", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", narrowCmpFn));
  llvm::SelectInst *narrowAddSel =
      llvm::cast<llvm::SelectInst>(builder.CreateSelect(
          narrowCmpFn->getArg(0), llvm::ConstantInt::get(i32, 0xd010),
          narrowCmpFn->getArg(1), "narrow.sel"));
  llvm::Value *narrowSum =
      builder.CreateAdd(narrowAddSel, llvm::ConstantInt::get(i32, 1), "sum");
  builder.CreateCall(
      sinkI64, {builder.CreateZExt(narrowSum, i64, "sum.wide")});
  builder.CreateRetVoid();

  // Positive 64-bit selects and PHIs flowing to store/call/ret/inttoptr.
  llvm::Function *selStoreFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i64, ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "select_store", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selStoreFn));
  llvm::SelectInst *selStore =
      llvm::cast<llvm::SelectInst>(builder.CreateSelect(
          selStoreFn->getArg(0), llvm::ConstantInt::get(i64, 0xd010),
          selStoreFn->getArg(1), "sel"));
  builder.CreateStore(selStore, selStoreFn->getArg(2));
  builder.CreateRetVoid();

  llvm::Function *selRetFn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "select_ret", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selRetFn));
  llvm::SelectInst *selRet =
      llvm::cast<llvm::SelectInst>(builder.CreateSelect(
          selRetFn->getArg(0), llvm::ConstantInt::get(i64, 0xd010),
          selRetFn->getArg(1), "sel"));
  builder.CreateRet(selRet);

  llvm::Function *selIntToPtrFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "select_inttoptr", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selIntToPtrFn));
  llvm::SelectInst *selIntToPtr =
      llvm::cast<llvm::SelectInst>(builder.CreateSelect(
          selIntToPtrFn->getArg(0), llvm::ConstantInt::get(i64, 0xd010),
          selIntToPtrFn->getArg(1), "sel"));
  builder.CreateCall(
      sinkPtr,
      {builder.CreateIntToPtr(selIntToPtr, ptrTy, "sel.ptr")});
  builder.CreateRetVoid();

  llvm::Function *phiCallFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i64}, false),
      llvm::GlobalValue::InternalLinkage, "phi_call", module);
  llvm::BasicBlock *phiCallEntry =
      llvm::BasicBlock::Create(context, "entry", phiCallFn);
  llvm::BasicBlock *phiCallLeft =
      llvm::BasicBlock::Create(context, "left", phiCallFn);
  llvm::BasicBlock *phiCallRight =
      llvm::BasicBlock::Create(context, "right", phiCallFn);
  llvm::BasicBlock *phiCallJoin =
      llvm::BasicBlock::Create(context, "join", phiCallFn);
  builder.SetInsertPoint(phiCallEntry);
  builder.CreateCondBr(phiCallFn->getArg(0), phiCallLeft, phiCallRight);
  builder.SetInsertPoint(phiCallLeft);
  builder.CreateBr(phiCallJoin);
  builder.SetInsertPoint(phiCallRight);
  builder.CreateBr(phiCallJoin);
  builder.SetInsertPoint(phiCallJoin);
  llvm::PHINode *phiCall = builder.CreatePHI(i64, 2, "phi");
  phiCall->addIncoming(llvm::ConstantInt::get(i64, 0xd010), phiCallLeft);
  phiCall->addIncoming(phiCallFn->getArg(1), phiCallRight);
  builder.CreateCall(sinkI64, {phiCall});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.VTableGlobalsCreated == 1,
               "select/phi address context test creates one vtable");
  ok &= expect(summary.VTableAddressPointsRewritten == 4,
               "only address-context select/phi constants are rewritten");
  ok &= expect(isConstantIntValue(selAdd->getTrueValue(), 0xd010) &&
                   isConstantIntValue(selSub->getTrueValue(), 0xd010) &&
                   isConstantIntValue(selCmp->getTrueValue(), 0xd010),
               "64-bit select arms flowing into add/sub/icmp stay constant");
  ok &= expect(isConstantIntValue(phiAdd->getIncomingValue(0), 0xd010) &&
                   isConstantIntValue(phiSub->getIncomingValue(0), 0xd010) &&
                   isConstantIntValue(phiCmp->getIncomingValue(0), 0xd010),
               "64-bit phi incoming values flowing into add/sub/icmp stay constant");
  ok &= expect(isConstantIntValue(narrowAddSel->getTrueValue(), 0xd010),
               "narrow select flowing into add stays constant");
  ok &= expect(isPtrToIntVTableAddressPoint(selStore->getTrueValue(),
                                            "notdec.vtable.d000", 2, 3, 64),
               "select store value rewritten");
  ok &= expect(isPtrToIntVTableAddressPoint(selRet->getTrueValue(),
                                            "notdec.vtable.d000", 2, 3, 64),
               "select return value rewritten");
  ok &= expect(isPtrToIntVTableAddressPoint(selIntToPtr->getTrueValue(),
                                            "notdec.vtable.d000", 2, 3, 64),
               "select inttoptr operand rewritten");
  ok &= expect(isPtrToIntVTableAddressPoint(phiCall->getIncomingValue(0),
                                            "notdec.vtable.d000", 2, 3, 64),
               "phi call argument rewritten");
  ok &= expect(module.getNamedGlobal(".str.d010") == nullptr,
               "select/phi negative cases create no string global");
  ok &= verifyModuleOk(module, "select/phi address context module");
  return ok;
}

bool testVTableSlotConflictNoNullAndInternalFailClosed() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("vtable-slot-conflicts", context);
    module.setDataLayout("e-p:64:64");
    NativeAddressResolver resolver;
    resolver.setPointerByteSize(8);
    auto addConflictGlobal = [&](llvm::StringRef name) {
      return new llvm::GlobalVariable(
          module, llvm::Type::getInt8Ty(context), /*isConstant=*/true,
          llvm::GlobalValue::InternalLinkage,
          llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0), name);
    };
    llvm::GlobalVariable *pureDefault =
        addConflictGlobal("__cxa_pure_virtual");
    llvm::GlobalVariable *pureZero =
        addConflictGlobal("pure_conflict_zero");
    addConflictGlobal("ext_conflict_addr");
    llvm::GlobalVariable *extZero = addConflictGlobal("ext_conflict_zero");
    llvm::GlobalVariable *pltZero = addConflictGlobal("plt_conflict_zero");
    addVTableGroup(
        resolver, 0x7000, 9,
        {makeVTableSubTable(
            0x7000, 0x7000, {}, 0, 0, "", false,
            {makeVTableSlot(CxxVTableSlotTargetKind::PureVirtual, 0x1111),
             makeVTableSlot(CxxVTableSlotTargetKind::PureVirtual, 0,
                            "pure_conflict_zero"),
             makeVTableSlot(CxxVTableSlotTargetKind::ExternalFunction, 0x2222,
                            "ext_conflict_addr"),
             makeVTableSlot(CxxVTableSlotTargetKind::ExternalFunction, 0,
                            "ext_conflict_zero"),
             makeVTableSlot(CxxVTableSlotTargetKind::PltStub, 0,
                            "plt_conflict_zero"),
             makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0x3333,
                            "missing_with_addr"),
             makeVTableSlot(CxxVTableSlotTargetKind::ExternalFunction, 0,
                            "")})});

    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(context);
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {ptrTy}, false),
        llvm::GlobalValue::InternalLinkage, "conflict_fn", module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    builder.CreateStore(llvm::ConstantInt::get(i64, 0x7010),
                        function->getArg(0));
    builder.CreateRetVoid();

    NativeRodataMaterializeOptions options;
    options.Resolver = &resolver;
    NativeRodataMaterializeSummary summary =
        runNativeRodataMaterialize(module, options);
    ok &= expect(summary.VTableGlobalsCreated == 1,
                 "slot conflict group creates one vtable global");
    ok &= expect(summary.VTableAddressPointsRewritten == 1,
                 "slot conflict group rewrites address point");
    llvm::ConstantArray *words =
        getVTableWords(module.getNamedGlobal("notdec.vtable.7000"));
    ok &= expect(words != nullptr && words->getNumOperands() == 9,
                 "slot conflict vtable has 9 words");
    if (words != nullptr && words->getNumOperands() == 9) {
      ok &= expect(
          !llvm::isa<llvm::ConstantPointerNull>(words->getOperand(2)) &&
              isIntToPtrWord(words->getOperand(2), 0x1111),
          "pure virtual conflict with address falls back to address");
      ok &= expect(words->getOperand(3) == pureZero,
                   "pure virtual zero-address conflict uses existing global");
      ok &= expect(isIntToPtrWord(words->getOperand(4), 0x2222),
                   "external conflict with address falls back to address");
      ok &= expect(words->getOperand(5) == extZero,
                   "external zero-address conflict uses existing global");
      ok &= expect(words->getOperand(6) == pltZero,
                   "plt stub zero-address conflict uses existing global");
      ok &= expect(isIntToPtrWord(words->getOperand(7), 0x3333),
                   "missing internal function with address uses address");
      ok &= expect(
          !llvm::isa<llvm::ConstantPointerNull>(words->getOperand(8)) &&
              llvm::isa<llvm::Function>(words->getOperand(8)),
          "empty external zero-address slot gets unique declaration");
    }
    ok &= expect(module.getFunction("__cxa_pure_virtual") == nullptr &&
                     module.getNamedGlobal("__cxa_pure_virtual") ==
                         pureDefault &&
                     module.getNamedGlobal("pure_conflict_zero") == pureZero &&
                     module.getNamedGlobal("ext_conflict_zero") == extZero &&
                     module.getNamedGlobal("plt_conflict_zero") == pltZero,
                 "conflicting globals are preserved and no null slot was written");
    ok &= verifyModuleOk(module, "slot conflict vtable module");
  }
  {
    NativeAddressResolver resolver;
    resolver.setPointerByteSize(8);
    addVTableGroup(
        resolver, 0x8000, 4,
        {makeVTableSubTable(
            0x8000, 0x8000, {}, 0, 0x8500, "rtti_should_not_exist", true,
            {makeVTableSlot(CxxVTableSlotTargetKind::ExternalFunction, 0x4444,
                            "ext_should_not_exist"),
             makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0,
                            "MISSING_INTERNAL")})});
    llvm::LLVMContext context;
    llvm::Module module("vtable-internal-missing", context);
    module.setDataLayout("e-p:64:64");
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(context);
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {ptrTy}, false),
        llvm::GlobalValue::InternalLinkage, "rejected_fn", module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::StoreInst *store = builder.CreateStore(
        llvm::ConstantInt::get(i64, 0x8010), function->getArg(0));
    builder.CreateRetVoid();
    const size_t globalsBefore = module.global_size();
    const size_t functionsBefore = module.size();
    NativeRodataMaterializeOptions options;
    options.Resolver = &resolver;
    NativeRodataMaterializeSummary summary =
        runNativeRodataMaterialize(module, options);
    ok &= expect(summary.VTableGlobalsCreated == 0 &&
                     summary.VTableAddressPointsRewritten == 0,
                 "missing internal zero-address slot fail-closes group");
    ok &= expect(module.global_size() == globalsBefore &&
                     module.size() == functionsBefore &&
                     module.getNamedGlobal("notdec.vtable.8000") == nullptr &&
                     module.getNamedGlobal("rtti_should_not_exist") ==
                         nullptr &&
                     module.getFunction("ext_should_not_exist") == nullptr &&
                     module.getNamedGlobal("notdec.rtti.8500") == nullptr,
                 "missing internal slot leaves zero residual declarations");
    ok &= expect(isConstantIntValue(store->getValueOperand(), 0x8010),
                 "missing internal slot leaves store constant");
    ok &= verifyModuleOk(module, "missing internal slot fail-closed module");
  }
  return ok;
}

bool testVTableMalformedGroupPrevalidationFailClosed() {
  bool ok = true;
  auto makeBaseGroup = []() {
    CxxVTableGroupEntry group;
    group.HeaderAddress = 0x7000;
    group.TotalWordCount = 7;
    group.SubTables.push_back(makeVTableSubTable(
        0x7000, 0x7000, {}, 0, 0x7500, "rtti_should_not_exist", true,
        {makeVTableSlot(CxxVTableSlotTargetKind::ExternalFunction, 0x4444,
                        "ext_should_not_exist")}));
    group.SubTables.push_back(makeVTableSubTable(
        0x7000, 0x7018, {}, -16, 0, "", false,
        {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x5555)}));
    return group;
  };
  auto checkRejected =
      [&](const std::string &label, CxxVTableGroupEntry group,
          std::function<void(CxxVTableGroupEntry &)> mutate = {}) {
        NativeAddressResolver resolver;
        resolver.setPointerByteSize(8);
        resolver.addCxxVTableGroup(std::move(group));
        ok &= expect(resolver.cxxVTableGroups().size() == 1,
                     label + " group stored");
        if (resolver.cxxVTableGroups().empty()) {
          return;
        }
        if (mutate) {
          auto &stored = const_cast<std::vector<CxxVTableGroupEntry> &>(
              resolver.cxxVTableGroups());
          mutate(stored.back());
        }
        llvm::LLVMContext context;
        llvm::Module module("vtable-malformed-" + label, context);
        module.setDataLayout("e-p:64:64");
        llvm::Type *i64 = llvm::Type::getInt64Ty(context);
        llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
        llvm::Type *voidTy = llvm::Type::getVoidTy(context);
        llvm::Function *function = llvm::Function::Create(
            llvm::FunctionType::get(voidTy, {ptrTy}, false),
            llvm::GlobalValue::InternalLinkage, "rejected_fn", module);
        llvm::IRBuilder<> builder(
            llvm::BasicBlock::Create(context, "entry", function));
        llvm::StoreInst *store = builder.CreateStore(
            llvm::ConstantInt::get(i64, 0x7010), function->getArg(0));
        builder.CreateRetVoid();
        const size_t globalsBefore = module.global_size();
        const size_t functionsBefore = module.size();
        NativeRodataMaterializeOptions options;
        options.Resolver = &resolver;
        NativeRodataMaterializeSummary summary =
            runNativeRodataMaterialize(module, options);
        ok &= expect(summary.VTableGlobalsCreated == 0 &&
                         summary.VTableAddressPointsRewritten == 0,
                     label + " rejects whole group");
        ok &= expect(module.global_size() == globalsBefore &&
                         module.size() == functionsBefore,
                     label + " leaves zero residual globals/functions");
        ok &= expect(module.getNamedGlobal("notdec.vtable.7000") == nullptr &&
                         module.getNamedGlobal("rtti_should_not_exist") ==
                             nullptr &&
                         module.getFunction("ext_should_not_exist") ==
                             nullptr,
                     label + " leaves no vtable/RTTI/external side effects");
        ok &= expect(isConstantIntValue(store->getValueOperand(), 0x7010),
                     label + " leaves store constant");
        ok &= verifyModuleOk(module, label + " malformed vtable module");
      };

  checkRejected("sibling-out-of-bounds", makeBaseGroup(),
                [](CxxVTableGroupEntry &group) {
                  group.SubTables[1].HeaderWordIndex = 100;
                  group.SubTables[1].AddressPointWordIndex = 102;
                });
  checkRejected("header-addresspoint-mismatch", makeBaseGroup(),
                [](CxxVTableGroupEntry &group) {
                  group.SubTables[1].AddressPointWordIndex = 6;
                });
  checkRejected("overlapping-subtables", makeBaseGroup(),
                [](CxxVTableGroupEntry &group) {
                  group.SubTables[1].HeaderWordIndex = 1;
                  group.SubTables[1].AddressPointWordIndex = 3;
                  group.SubTables[1].Slots[0].Index = 0;
                });
  checkRejected("slot-index-crosses-sibling", makeBaseGroup(),
                [](CxxVTableGroupEntry &group) {
                  group.SubTables[0].Slots[0].Index = 3;
                });
  checkRejected("leading-offset-underflow", makeBaseGroup(),
                [](CxxVTableGroupEntry &group) {
                  group.SubTables[1].LeadingOffsetWords = {-8, -16, -24, -32};
                });
  CxxVTableGroupEntry duplicateSlotGroup;
  duplicateSlotGroup.HeaderAddress = 0x7000;
  duplicateSlotGroup.TotalWordCount = 4;
  duplicateSlotGroup.SubTables.push_back(makeVTableSubTable(
      0x7000, 0x7000, {}, 0, 0, "", false,
      {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x1111),
       makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x2222)}));
  checkRejected("duplicate-slot-index", duplicateSlotGroup,
                [](CxxVTableGroupEntry &group) {
                  group.SubTables[0].Slots[1].Index = 0;
                });
  return ok;
}

bool testVTableConstantExprZExtNonNeg() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-constexpr-nneg", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  addVTableGroup(
      resolver, 0x7000, 3,
      {makeVTableSubTable(
          0x7000, 0x7000, {}, 0, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x1234)})});

  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *sinkI64 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
  llvm::IRBuilder<> builder(context);
  auto makeNestedPtrToInt = [&]() -> llvm::Constant * {
    llvm::Constant *inner = llvm::ConstantExpr::getIntToPtr(
        llvm::ConstantInt::get(i64, 0x7010), ptrTy);
    return llvm::ConstantExpr::getPtrToInt(inner, i32);
  };

  llvm::Function *zextFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "nested_zext", module);
  llvm::BasicBlock *zextEntry =
      llvm::BasicBlock::Create(context, "entry", zextFn);
  auto *nestedZext =
      new llvm::ZExtInst(makeNestedPtrToInt(), i64, "wide", zextEntry);
  nestedZext->setNonNeg(true);
  builder.SetInsertPoint(zextEntry);
  builder.CreateCall(sinkI64, {nestedZext});
  builder.CreateRetVoid();

  llvm::Function *selectFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i32}, false),
      llvm::GlobalValue::InternalLinkage, "nested_select", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", selectFn));
  llvm::SelectInst *nestedSelect =
      llvm::cast<llvm::SelectInst>(builder.CreateSelect(
          selectFn->getArg(0), makeNestedPtrToInt(), selectFn->getArg(1),
          "sel"));
  auto *wideSelect = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(nestedSelect, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {wideSelect});
  builder.CreateRetVoid();

  llvm::Function *phiFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i1, i32}, false),
      llvm::GlobalValue::InternalLinkage, "nested_phi", module);
  llvm::BasicBlock *phiEntry =
      llvm::BasicBlock::Create(context, "entry", phiFn);
  llvm::BasicBlock *phiLeft =
      llvm::BasicBlock::Create(context, "left", phiFn);
  llvm::BasicBlock *phiRight =
      llvm::BasicBlock::Create(context, "right", phiFn);
  llvm::BasicBlock *phiJoin =
      llvm::BasicBlock::Create(context, "join", phiFn);
  builder.SetInsertPoint(phiEntry);
  builder.CreateCondBr(phiFn->getArg(0), phiLeft, phiRight);
  builder.SetInsertPoint(phiLeft);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiRight);
  builder.CreateBr(phiJoin);
  builder.SetInsertPoint(phiJoin);
  llvm::PHINode *nestedPhi = builder.CreatePHI(i32, 2, "phi");
  nestedPhi->addIncoming(makeNestedPtrToInt(), phiLeft);
  nestedPhi->addIncoming(phiFn->getArg(1), phiRight);
  auto *widePhi = llvm::cast<llvm::ZExtInst>(
      builder.CreateZExt(nestedPhi, i64, "wide", /*IsNonNeg=*/true));
  builder.CreateCall(sinkI64, {widePhi});
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);

  ok &= expect(summary.VTableGlobalsCreated == 1,
               "nested ConstantExpr vtable creates one global");
  ok &= expect(summary.ConstantExprIntToPtrRewritten >= 1,
               "nested ConstantExpr inttoptr rewritten");
  ok &= expect(
      isPtrToIntVTableAddressPoint(nestedZext->getOperand(0),
                                   "notdec.vtable.7000", 2, 3, 32) &&
          !nestedZext->hasNonNeg(),
      "nested ConstantExpr zext nneg cleans its nneg flag");
  ok &= expect(
      isPtrToIntVTableAddressPoint(nestedSelect->getTrueValue(),
                                   "notdec.vtable.7000", 2, 3, 32) &&
          !wideSelect->hasNonNeg(),
      "nested ConstantExpr in narrow select arm clears downstream nneg");
  ok &= expect(
      isPtrToIntVTableAddressPoint(nestedPhi->getIncomingValue(0),
                                   "notdec.vtable.7000", 2, 3, 32) &&
          !widePhi->hasNonNeg(),
      "nested ConstantExpr in narrow phi arm clears downstream nneg");
  ok &= verifyModuleOk(module, "nested ConstantExpr nneg module");
  return ok;
}

bool testVTablePointerWidth32() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-pointer-width-32", context);
  module.setDataLayout("e-p:32:32");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(4);
  addVTableGroup(
      resolver, 0x7000, 6,
      {makeVTableSubTable(
          0x7000, 0x7008, {-4, 8}, -4, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::InternalFunction, 0x1000,
                          "FUN32"),
           makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x1234)},
          /*pointerSize=*/4)});
  ok &= expect(resolver.cxxVTableGroups().size() == 1,
               "32-bit vtable group stored");

  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *target = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, false),
      llvm::GlobalValue::InternalLinkage, "FUN32", module);
  llvm::IRBuilder<> targetBuilder(
      llvm::BasicBlock::Create(context, "entry", target));
  targetBuilder.CreateRetVoid();
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "vtable32_fn", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::StoreInst *store = builder.CreateStore(
      llvm::ConstantInt::get(i32, 0x7010), function->getArg(0));
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 1 &&
                   summary.VTableAddressPointsRewritten == 1,
               "32-bit vtable materializes address point");
  llvm::GlobalVariable *global =
      module.getNamedGlobal("notdec.vtable.7000");
  ok &= expect(global != nullptr && global->isConstant() &&
                   global->hasInternalLinkage() &&
                   global->getAlign() == llvm::Align(4),
               "32-bit vtable global uses 4-byte alignment");
  llvm::ConstantArray *words = getVTableWords(global);
  ok &= expect(words != nullptr && words->getNumOperands() == 6,
               "32-bit vtable has 6 words");
  if (words != nullptr && words->getNumOperands() == 6) {
    ok &= expect(isIntToPtrWord(words->getOperand(0), -4, 32) &&
                     isIntToPtrWord(words->getOperand(1), 8, 32),
                 "32-bit leading offset words truncate to i32");
    ok &= expect(isIntToPtrWord(words->getOperand(2), -4, 32),
                 "32-bit negative offset-to-top truncates to i32");
    ok &= expect(
        llvm::isa<llvm::ConstantPointerNull>(words->getOperand(3)),
        "32-bit typeinfo absent is null");
    ok &= expect(words->getOperand(4) == target,
                 "32-bit internal slot points to function");
    ok &= expect(isIntToPtrWord(words->getOperand(5), 0x1234, 32),
                 "32-bit unresolved slot encoded as i32 inttoptr");
  }
  ok &= expect(isPtrToIntVTableAddressPoint(store->getValueOperand(),
                                            "notdec.vtable.7000", 4, 6, 32),
               "32-bit store uses i32 address point GEP");
  ok &= verifyModuleOk(module, "32-bit vtable module");
  return ok;
}

bool testVTablePointerWidthMismatchSkipsVTable() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-pointer-width-mismatch", context);
  module.setDataLayout("e-p:32:32");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  addVTableGroup(
      resolver, 0x7000, 3,
      {makeVTableSubTable(
          0x7000, 0x7000, {}, 0, 0, "", false,
          {makeVTableSlot(CxxVTableSlotTargetKind::Unresolved, 0x1234)})});
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "mismatch_fn", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::StoreInst *store = builder.CreateStore(
      llvm::ConstantInt::get(i64, 0x7010), function->getArg(0));
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 0 &&
                   summary.VTableAddressPointsRewritten == 0,
               "data layout pointer-size mismatch skips vtable materialization");
  ok &= expect(module.getNamedGlobal("notdec.vtable.7000") == nullptr,
               "pointer-size mismatch creates no vtable global");
  ok &= expect(isConstantIntValue(store->getValueOperand(), 0x7010),
               "pointer-size mismatch leaves store constant");
  ok &= verifyModuleOk(module, "pointer-size mismatch module");
  return ok;
}

bool testVTableRttiIdentityDedup() {
  bool ok = true;
  llvm::LLVMContext context;
  llvm::Module module("vtable-rtti-identity", context);
  module.setDataLayout("e-p:64:64");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  addVTableGroup(
      resolver, 0xa000, 3,
      {makeVTableSubTable(0xa000, 0xa000, {}, 0, 0xa100, "_ZTI3Foo", true,
                          {})});
  addVTableGroup(
      resolver, 0xa200, 3,
      {makeVTableSubTable(0xa200, 0xa200, {}, 0, 0xa100, "", true, {})});
  addVTableGroup(
      resolver, 0xa400, 3,
      {makeVTableSubTable(0xa400, 0xa400, {}, 0, 0, "_ZTI3BadOne", true,
                          {})});
  addVTableGroup(
      resolver, 0xa600, 3,
      {makeVTableSubTable(0xa600, 0xa600, {}, 0, 0, "_ZTI3BadTwo", true,
                          {})});
  addVTableGroup(
      resolver, 0xa800, 3,
      {makeVTableSubTable(0xa800, 0xa800, {}, 0, 0, "_ZTI3BadOne", true,
                          {})});

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  auto *existingVTableNameCollision = new llvm::GlobalVariable(
      module, i8, /*isConstant=*/true, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8, 0), "notdec.vtable.a000");
  for (const char *name : {"_ZTI3BadOne", "_ZTI3BadTwo"}) {
    llvm::Function::Create(
        llvm::FunctionType::get(voidTy, false),
        llvm::GlobalValue::ExternalLinkage, name, module);
  }
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {ptrTy}, false),
      llvm::GlobalValue::InternalLinkage, "rtti_refs", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::SmallVector<llvm::StoreInst *, 5> stores;
  for (uint64_t va : {0xa010, 0xa210, 0xa410, 0xa610, 0xa810}) {
    stores.push_back(
        builder.CreateStore(llvm::ConstantInt::get(i64, va),
                            function->getArg(0)));
  }
  builder.CreateRetVoid();

  NativeRodataMaterializeOptions options;
  options.Resolver = &resolver;
  NativeRodataMaterializeSummary summary =
      runNativeRodataMaterialize(module, options);
  ok &= expect(summary.VTableGlobalsCreated == 5 &&
                   summary.VTableAddressPointsRewritten == 5,
               "RTTI identity groups all materialize");
  llvm::GlobalVariable *renamedVTable =
      module.getNamedGlobal("notdec.vtable.a000_1");
  ok &= expect(renamedVTable != nullptr &&
                   existingVTableNameCollision->getName() ==
                       "notdec.vtable.a000" &&
                   isPtrToIntVTableAddressPoint(
                       stores[0]->getValueOperand(),
                       "notdec.vtable.a000_1", 2, 3, 64),
               "notdec.vtable name collision is uniquified");
  llvm::ConstantArray *wordsA =
      getVTableWords(module.getNamedGlobal("notdec.vtable.a000_1"));
  llvm::ConstantArray *wordsB =
      getVTableWords(module.getNamedGlobal("notdec.vtable.a200"));
  llvm::ConstantArray *wordsC =
      getVTableWords(module.getNamedGlobal("notdec.vtable.a400"));
  llvm::ConstantArray *wordsD =
      getVTableWords(module.getNamedGlobal("notdec.vtable.a600"));
  llvm::ConstantArray *wordsE =
      getVTableWords(module.getNamedGlobal("notdec.vtable.a800"));
  ok &= expect(wordsA != nullptr && wordsB != nullptr && wordsC != nullptr &&
                   wordsD != nullptr && wordsE != nullptr,
               "all RTTI vtable word arrays exist");
  if (wordsA != nullptr && wordsB != nullptr && wordsC != nullptr &&
      wordsD != nullptr && wordsE != nullptr &&
      wordsA->getNumOperands() == 3 && wordsB->getNumOperands() == 3 &&
      wordsC->getNumOperands() == 3 && wordsD->getNumOperands() == 3 &&
      wordsE->getNumOperands() == 3) {
    llvm::GlobalVariable *foo =
        module.getNamedGlobal("_ZTI3Foo");
    ok &= expect(foo != nullptr && foo->isDeclaration() &&
                     foo->isConstant() &&
                     wordsA->getOperand(1) == foo &&
                     wordsB->getOperand(1) == foo &&
                     module.getNamedGlobal("notdec.rtti.a100") == nullptr,
                 "symbol and anonymous RTTI paths share address identity");
    llvm::GlobalVariable *rttiOne =
        llvm::dyn_cast<llvm::GlobalVariable>(wordsC->getOperand(1));
    llvm::GlobalVariable *rttiTwo =
        llvm::dyn_cast<llvm::GlobalVariable>(wordsD->getOperand(1));
    ok &= expect(rttiOne != nullptr && rttiTwo != nullptr &&
                     rttiOne != rttiTwo &&
                     wordsE->getOperand(1) == rttiOne,
                 "zero-address conflicting RTTI symbols get distinct markers");
    ok &= expect(rttiOne != nullptr &&
                     (rttiOne->getName() == "notdec.rtti.0" ||
                      rttiTwo->getName() == "notdec.rtti.0") &&
                     rttiTwo != nullptr &&
                     rttiOne->getName() != rttiTwo->getName(),
                 "zero-address conflicting markers do not share a name");
  }
  ok &= verifyModuleOk(module, "RTTI identity dedup module");
  return ok;
}

bool testMaterializeVTablesConfigValidation() {
  bool ok = true;
  for (const char *config :
       {R"({"schema_version": 1, "pipeline": [{"stage": "rodata-materialize", "options": {"materialize_vtables": "false"}}]})",
        R"({"schema_version": 1, "pipeline": [{"stage": "rodata-materialize", "options": {"materialize_vtables": 1}}]})",
        R"({"schema_version": 1, "pipeline": [{"stage": "rodata-materialize", "options": {"materialize_vtables": null}}]})"}) {
    std::string error;
    auto parsed = parseNativeConfig(config, "/tmp/rodata-vtables-invalid.json",
                                    NativePipelineInput::Binary, error);
    ok &= expect(!parsed.has_value() &&
                     error.find("materialize_vtables") != std::string::npos,
                 "invalid materialize_vtables type rejected: " + error);
  }
  return ok;
}

bool testPureCNoVTableImpact() {
  bool ok = true;
  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  std::vector<uint8_t> bytes(0x20, 0);
  putString(bytes, 0x5000, 0x5000, "pure-c string");
  resolver.addReadOnlyMemorySegment(0x5000, bytes);
  resolver.addImmutableDataRange(0x5000, 0x20);
  ok &= expect(resolver.cxxVTableGroups().empty(),
               "pure C resolver has no vtable groups");

  auto populate = [](llvm::Module &module) {
    llvm::LLVMContext &context = module.getContext();
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(context);
    llvm::Function *sink = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {i64}, false),
        llvm::GlobalValue::ExternalLinkage, "sink_i64", module);
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {ptrTy}, false),
        llvm::GlobalValue::InternalLinkage, "pure_c_fn", module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    builder.CreateCall(sink, {llvm::ConstantInt::get(i64, 0x5000)});
    builder.CreateStore(llvm::ConstantInt::get(i64, 42),
                        function->getArg(0));
    builder.CreateRetVoid();
  };

  llvm::LLVMContext context;
  llvm::Module enabledModule("pure-c", context);
  enabledModule.setDataLayout("e-p:64:64");
  llvm::Module disabledModule("pure-c", context);
  disabledModule.setDataLayout("e-p:64:64");
  populate(enabledModule);
  populate(disabledModule);

  NativeRodataMaterializeOptions enabledOptions;
  enabledOptions.Resolver = &resolver;
  NativeRodataMaterializeOptions disabledOptions = enabledOptions;
  disabledOptions.MaterializeVTables = false;
  NativeRodataMaterializeSummary enabledSummary =
      runNativeRodataMaterialize(enabledModule, enabledOptions);
  NativeRodataMaterializeSummary disabledSummary =
      runNativeRodataMaterialize(disabledModule, disabledOptions);
  ok &= expect(enabledSummary.VTableGlobalsCreated == 0 &&
                   enabledSummary.VTableAddressPointsRewritten == 0 &&
                   disabledSummary.VTableGlobalsCreated == 0 &&
                   disabledSummary.VTableAddressPointsRewritten == 0,
               "pure C vtable counts remain zero");
  ok &= expect(enabledModule.getNamedGlobal("notdec.vtable.5000") ==
                   nullptr,
               "pure C has no vtable globals");

  std::string enabledIR;
  std::string disabledIR;
  llvm::raw_string_ostream enabledStream(enabledIR);
  llvm::raw_string_ostream disabledStream(disabledIR);
  enabledModule.print(enabledStream, nullptr);
  disabledModule.print(disabledStream, nullptr);
  enabledStream.flush();
  disabledStream.flush();
  ok &= expect(enabledIR == disabledIR,
               "pure C IR is byte-identical with MaterializeVTables on/off");
  ok &= expect(enabledIR.find("notdec.vtable") == std::string::npos,
               "pure C IR contains no vtable globals");
  ok &= expect(enabledModule.getNamedGlobal(".str.5000") != nullptr,
               "pure C string materialization still applies");
  ok &= verifyModuleOk(enabledModule, "pure C enabled module");
  ok &= verifyModuleOk(disabledModule, "pure C disabled module");
  return ok;
}

} // namespace

int main() {
  bool ok = true;
  ok &= testPointerWidth64();
  ok &= testPastNulAndUnsafeIntToPtrUses();
  ok &= testEmptyImmutableDataRanges();
  ok &= testReturnStringMaterialization();
  ok &= testConstantExprSkippedAndOverride();
  ok &= testConstantExprGlobalInitializerUntouched();
  ok &= testPointerWidth32();
  ok &= testNarrowAddressPhiSelectMaterialization();
  ok &= testNarrowAddressClearsZExtNonNeg();
  ok &= testNarrowAddressMultiUseRejectsMaterialization();
  ok &= testNarrowAddressPhiCycles();
  ok &= testNarrowAddressRejectsNonZeroAddressSpace();
  ok &= testPipelineIntegration();
  ok &= testSharedEmptyCStringCallArgument();
  ok &= testSharedEmptyCStringBoundaryRejections();
  ok &= testDeterministicMaterializationOrder();
  ok &= testSharedConstantExprMultipleUsesDeterministic();
  ok &= testVTableSingleInheritancePrimary();
  ok &= testVTableMultipleInheritanceSameGroup();
  ok &= testVTableLeadingOffsetsRttiAndPureVirtual();
  ok &= testVTableExternalRttiAndConflictFallback();
  ok &= testVTableIntToPtrAndConstantExprReplacement();
  ok &= testVTableSelectPhiCallArgAndZExtNonNeg();
  ok &= testVTableMaterializeDisabled();
  ok &= testVTableInvalidGroupsFailClosed();
  ok &= testVTablePrintableBytesPriority();
  ok &= testVTable64BitSelectPhiAddressContext();
  ok &= testVTableSlotConflictNoNullAndInternalFailClosed();
  ok &= testVTableMalformedGroupPrevalidationFailClosed();
  ok &= testVTableConstantExprZExtNonNeg();
  ok &= testVTablePointerWidth32();
  ok &= testVTablePointerWidthMismatchSkipsVTable();
  ok &= testVTableRttiIdentityDedup();
  ok &= testMaterializeVTablesConfigValidation();
  ok &= testPureCNoVTableImpact();
  return ok ? 0 : 1;
}
