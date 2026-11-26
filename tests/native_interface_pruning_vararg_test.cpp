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

// 变参函数只禁止删固定形参（会移动 vararg 布局），返回字段可以裁；
// 重建调用点时必须保留固定形参之后的尾参。
int main() {
  llvm::LLVMContext context;
  llvm::Module module("native-interface-pruning-vararg-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::StructType *retTy = llvm::StructType::get(context, {i64, i64, i64});
  llvm::Function *varargMid = llvm::Function::Create(
      llvm::FunctionType::get(retTy, {i64}, /*isVarArg=*/true),
      llvm::GlobalValue::InternalLinkage, "vararg_mid", module);
  varargMid->getArg(0)->setName("used");
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", varargMid);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value =
      builder.CreateAdd(varargMid->getArg(0), llvm::ConstantInt::get(i64, 1),
                        "value");
  llvm::Value *aggregate = llvm::Constant::getNullValue(retTy);
  aggregate = builder.CreateInsertValue(aggregate, value, {0});
  aggregate = builder.CreateInsertValue(
      aggregate, llvm::ConstantInt::get(i64, 7), {1});
  aggregate = builder.CreateInsertValue(
      aggregate, llvm::ConstantInt::get(i64, 8), {2});
  builder.CreateRet(aggregate);

  llvm::Function *root = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "root", module);
  llvm::BasicBlock *rootEntry = llvm::BasicBlock::Create(context, "entry", root);
  builder.SetInsertPoint(rootEntry);
  llvm::CallInst *call = builder.CreateCall(
      llvm::FunctionCallee(varargMid->getFunctionType(), varargMid),
      {root->getArg(0), llvm::ConstantInt::get(i64, 5),
       llvm::ConstantInt::get(i64, 6)});
  llvm::Value *field0 = builder.CreateExtractValue(call, {0}, "field0");
  builder.CreateRet(field0);

  notdec::bin2llvm::NativeInterfacePruningOptions options;
  notdec::bin2llvm::NativeInterfacePruningResult result =
      notdec::bin2llvm::analyzeNativeInterface(module, options);
  bool ok = true;
  const auto &droppedReturns = result.DroppedReturns["vararg_mid"];
  ok &= droppedReturns.size() == 2 && droppedReturns[0] == 1 &&
        droppedReturns[1] == 2;
  ok &= result.UnusedParams.find("vararg_mid") == result.UnusedParams.end();
  if (!ok) {
    std::cerr << "analysis: unexpected drop sets for vararg callee\n";
    return 1;
  }

  auto applied =
      notdec::bin2llvm::applyNativeInterfacePruning(module, result, true, true);
  ok &= applied.FunctionsRebuilt == 1 && applied.ReturnFieldsRemoved == 2 &&
        applied.ParamsRemoved == 0;
  llvm::Function *newMid = module.getFunction("vararg_mid");
  ok &= newMid != nullptr && newMid->isVarArg() && newMid->arg_size() == 1 &&
        newMid->getReturnType()->isIntegerTy(64);
  llvm::CallInst *newCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(root)) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (candidate->getCalledFunction() == newMid) {
        newCall = candidate;
        break;
      }
    }
  }
  // 1 个固定形参 + 2 个尾参都要在。
  ok &= newCall != nullptr && newCall->arg_size() == 3 &&
        newCall->getType()->isIntegerTy(64);
  if (!ok) {
    std::cerr << "apply: unexpected rebuilt vararg IR\n";
    module.print(llvm::errs(), nullptr);
    return 1;
  }
  std::string error;
  llvm::raw_string_ostream stream(error);
  if (llvm::verifyModule(module, &stream)) {
    std::cerr << "verify failed: " << stream.str() << "\n";
    return 1;
  }
  std::cout << "native-interface-pruning-vararg-test: OK\n";
  return 0;
}
