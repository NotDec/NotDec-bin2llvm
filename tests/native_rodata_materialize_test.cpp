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
#include "llvm/IR/Verifier.h"

#include <algorithm>
#include <cstring>
#include <cstdint>
#include <iostream>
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
                       stage.RodataMaterialize.MaterializeDirectData,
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
                          .MaterializeDirectData,
                 "parsed rodata-materialize options");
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
  ok &= testPipelineIntegration();
  return ok ? 0 : 1;
}
