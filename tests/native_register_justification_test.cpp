#include "RegisterTestHarness.h"

#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceJustification.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include <algorithm>
#include <iostream>
#include <vector>

namespace {

bool testReturnAndParamJustification() {
  llvm::LLVMContext context;
  llvm::Module module("native-register-interface-justification", context);
  attachTestAbi(module);

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::StructType *returnType =
      llvm::StructType::get(context, {i64, i64});
  llvm::GlobalVariable *rdiGlobal = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsiGlobal = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdxGlobal = createRegisterGlobal(module, "RDX");
  (void)rdiGlobal;

  // mid(RDI, RSI, RDX) -> {sum=RDI+RDX, 7}：RDX 只出现在有用的返回字段 0，
  // 但调用点传的是 RDX 裸读；RSI 完全没用。
  llvm::Function *mid = llvm::Function::Create(
      llvm::FunctionType::get(returnType, {i64, i64, i64}, false),
      llvm::GlobalValue::InternalLinkage, "mid", module);
  llvm::BasicBlock *midEntry =
      llvm::BasicBlock::Create(context, "entry", mid);
  llvm::IRBuilder<> builder(midEntry);
  llvm::Value *sum = builder.CreateAdd(mid->getArg(0), mid->getArg(2), "sum");
  llvm::Value *first =
      builder.CreateInsertValue(llvm::UndefValue::get(returnType), sum, 0);
  llvm::Value *second = builder.CreateInsertValue(
      first, llvm::ConstantInt::get(i64, 7), 1);
  builder.CreateRet(second);

  // root(RDI) -> i64，external：返回是真实 sink；只取 mid 的字段 0。
  llvm::Function *root = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "root", module);
  llvm::BasicBlock *rootEntry =
      llvm::BasicBlock::Create(context, "entry", root);
  builder.SetInsertPoint(rootEntry);
  llvm::Value *rsiBare = loadRegister(builder, rsiGlobal, "RSI", "RSI.bare");
  llvm::Value *rdxBare = loadRegister(builder, rdxGlobal, "RDX", "RDX.bare");
  llvm::CallInst *call =
      builder.CreateCall(mid, {root->getArg(0), rsiBare, rdxBare});
  llvm::Value *field0 = builder.CreateExtractValue(call, {0}, "ret0");
  builder.CreateRet(field0);

  notdec::bin2llvm::NativeRegisterInterfaceJustificationOptions options;
  options.Report = false;
  notdec::bin2llvm::NativeInterfaceJustification result =
      notdec::bin2llvm::justifyNativeRegisterInterface(module, options);

  bool ok = expect(result.DroppedReturns.count("mid") != 0 &&
                       result.DroppedReturns["mid"].size() == 1 &&
                       result.DroppedReturns["mid"][0] == 1,
                   "unused mid return field 1 was not dropped");
  ok = expect(result.DroppedReturns.count("root") == 0,
              "external root return must be kept") &&
       ok;

  const std::vector<unsigned> &midParams = result.DroppedParams["mid"];
  ok = expect(std::find(midParams.begin(), midParams.end(), 1u) !=
                      midParams.end(),
                  "unused RSI param was not dropped") &&
       ok;
  ok = expect(std::find(midParams.begin(), midParams.end(), 0u) ==
                      midParams.end(),
                  "fed RDI param was dropped") &&
       ok;
  ok = expect(std::find(midParams.begin(), midParams.end(), 2u) ==
                      midParams.end(),
                  "single-callsite bare RDX param should be cost-rejected") &&
       ok;
  ok = expect(result.UnusedParams.count("mid") != 0 &&
                      result.UnusedParams["mid"] ==
                          std::vector<unsigned>{1},
                  "only RSI should be classified unused") &&
       ok;
  ok = expect(result.Summary.DroppedParamsBeneficial == 1 &&
                      result.Summary.DroppedParamsCostRejected == 1,
                  "param cost model counters are wrong") &&
       ok;

  notdec::bin2llvm::NativeInterfaceJustificationApplySummary applied =
      notdec::bin2llvm::applyNativeRegisterInterfaceJustification(module,
                                                                  result);
  ok = expect(applied.ReturnFieldsCleared == 1,
              "return field binding was not cleared") &&
       ok;

  auto *ret = llvm::dyn_cast<llvm::ReturnInst>(
      mid->getEntryBlock().getTerminator());
  auto *insert = ret == nullptr
                     ? nullptr
                     : llvm::dyn_cast<llvm::InsertValueInst>(
                           ret->getReturnValue());
  auto *zero = insert == nullptr
                   ? nullptr
                   : llvm::dyn_cast<llvm::ConstantInt>(
                         insert->getInsertedValueOperand());
  ok = expect(insert != nullptr && insert->getNumIndices() == 1 &&
                      insert->getIndices()[0] == 1 && zero != nullptr &&
                      zero->isZero(),
                  "mid field 1 was not replaced with zero") &&
       ok;
  ok = expect(verifyOk(module, "verifier failed after justification apply"),
              "") &&
       ok;

  if (!ok) {
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

} // namespace

int main() {
  bool ok = testReturnAndParamJustification();
  if (!ok) {
    std::cerr << "native-register-interface-justification: FAILED\n";
    return 1;
  }
  std::cout << "native-register-interface-justification: OK\n";
  return 0;
}
