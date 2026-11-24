#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <iostream>

int main() {
  llvm::LLVMContext context;
  llvm::Module module("native-interface-pruning-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::StructType *retTy = llvm::StructType::get(context, {i64, i64});
  llvm::Function *mid = llvm::Function::Create(
      llvm::FunctionType::get(retTy, {i64, i64}, false),
      llvm::GlobalValue::InternalLinkage, "mid", module);
  mid->getArg(0)->setName("used");
  mid->getArg(1)->setName("unused");
  llvm::BasicBlock *midEntry =
      llvm::BasicBlock::Create(context, "entry", mid);
  llvm::IRBuilder<> builder(midEntry);
  llvm::Value *value = builder.CreateAdd(
      mid->getArg(0), llvm::ConstantInt::get(i64, 1), "value");
  llvm::Value *aggregate = llvm::Constant::getNullValue(retTy);
  aggregate = builder.CreateInsertValue(aggregate, value, {0});
  aggregate = builder.CreateInsertValue(
      aggregate, llvm::ConstantInt::get(i64, 7), {1});
  builder.CreateRet(aggregate);

  llvm::Function *root = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "root", module);
  llvm::BasicBlock *rootEntry =
      llvm::BasicBlock::Create(context, "entry", root);
  builder.SetInsertPoint(rootEntry);
  llvm::CallInst *call = builder.CreateCall(
      mid, {root->getArg(0), llvm::ConstantInt::get(i64, 9)});
  llvm::Value *field0 = builder.CreateExtractValue(call, {0}, "field0");
  builder.CreateRet(field0);

  notdec::bin2llvm::NativeInterfacePruningOptions options;
  notdec::bin2llvm::NativeInterfacePruningResult result =
      notdec::bin2llvm::analyzeNativeInterface(module, options);
  bool ok = true;
  const auto &droppedReturns = result.DroppedReturns["mid"];
  ok &= droppedReturns.size() == 1 && droppedReturns[0] == 1;
  const auto &unusedParams = result.UnusedParams["mid"];
  ok &= unusedParams.size() == 1 && unusedParams[0] == 1;
  if (!ok) {
    std::cerr << "analysis: unexpected drop sets\n";
    return 1;
  }
  auto applied =
      notdec::bin2llvm::applyNativeInterfacePruning(module, result, true, true);
  ok &= applied.FunctionsRebuilt == 1 && applied.ReturnFieldsRemoved == 1 &&
        applied.ParamsRemoved == 1;
  llvm::Function *newMid = module.getFunction("mid");
  ok &= newMid != nullptr && newMid->arg_size() == 1 &&
        newMid->getReturnType()->isIntegerTy(64);
  // root 里的 mid 调用：实参只剩 1 个，返回 i64，extractvalue 已被调用值替代。
  llvm::CallInst *newCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(root)) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (candidate->getCalledFunction() == newMid) {
        newCall = candidate;
        break;
      }
    }
  }
  ok &= newCall != nullptr && newCall->arg_size() == 1 &&
        newCall->getType()->isIntegerTy(64);
  if (!ok) {
    std::cerr << "apply: unexpected rebuilt IR\n";
    module.print(llvm::errs(), nullptr);
    return 1;
  }
  std::string error;
  llvm::raw_string_ostream stream(error);
  if (llvm::verifyModule(module, &stream)) {
    std::cerr << "verify failed: " << stream.str() << "\n";
    return 1;
  }
  std::cout << "native-interface-pruning-test: OK\n";
  return 0;
}
