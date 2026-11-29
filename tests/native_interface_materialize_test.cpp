#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <iostream>

namespace {

bool expect(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << "\n";
  }
  return condition;
}

llvm::CallInst *findCall(llvm::Function *function, llvm::StringRef calleeName) {
  if (function == nullptr) {
    return nullptr;
  }
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &instruction : block) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName() == calleeName) {
        return call;
      }
    }
  }
  return nullptr;
}

} // namespace

int main() {
  llvm::LLVMContext context;
  llvm::Module module("native-interface-materialize-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::StructType *pairTy = llvm::StructType::get(context, {i64, i64});

  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "sink", module);
  llvm::IRBuilder<> builder(context);

  // 1) 形参裁剪 + 调用点重写。
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64, i64}, false),
      llvm::GlobalValue::InternalLinkage, "callee", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", callee));
  builder.CreateRet(builder.CreateAdd(callee->getArg(0),
                                      llvm::ConstantInt::get(i64, 1), "r"));
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "caller", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Value *call1 = builder.CreateCall(
      callee, {llvm::ConstantInt::get(i64, 1), llvm::ConstantInt::get(i64, 2)});
  // 指令级 metadata 引用一个全局值（callee 函数）：callee 被替换成新函数后，
  // metadata 必须重映射到新函数，而不是留下旧函数指针。
  llvm::MDNode *selfRef = llvm::MDNode::get(
      context, llvm::ValueAsMetadata::get(callee));
  llvm::cast<llvm::Instruction>(call1)->setMetadata("test.ref", selfRef);
  builder.CreateCall(sink, {call1});
  builder.CreateRetVoid();

  // 2) 结构体返回裁成单字段，extract 直接映射到新 call。
  llvm::Function *pair = llvm::Function::Create(
      llvm::FunctionType::get(pairTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "pair", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", pair));
  llvm::Value *pv = llvm::Constant::getNullValue(pairTy);
  pv = builder.CreateInsertValue(pv, llvm::ConstantInt::get(i64, 1), {0});
  pv = builder.CreateInsertValue(pv, llvm::ConstantInt::get(i64, 2), {1});
  builder.CreateRet(pv);
  llvm::Function *pairUser = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "pair_user", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", pairUser));
  llvm::Value *pCall = builder.CreateCall(pair, {});
  llvm::Value *field0 = builder.CreateExtractValue(pCall, {0});
  builder.CreateCall(sink, {field0});
  builder.CreateRetVoid();

  // 3) pin 函数内部调用被裁函数，pin 签名不变。
  llvm::Function *inner = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64, i64}, false),
      llvm::GlobalValue::InternalLinkage, "inner", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", inner));
  builder.CreateRet(builder.CreateAdd(inner->getArg(0),
                                      llvm::ConstantInt::get(i64, 1), "ir"));
  llvm::Function *outer = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "outer", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", outer));
  llvm::Value *innerCall =
      builder.CreateCall(inner, {outer->getArg(0), llvm::ConstantInt::get(i64, 0)});
  builder.CreateRet(innerCall);

  // 4) vararg：固定形参保留、尾参保留；死返回裁成 void。
  llvm::Function *var = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, true),
      llvm::GlobalValue::InternalLinkage, "var", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", var));
  builder.CreateRet(var->getArg(0));
  llvm::Function *varUser = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "var_user", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", varUser));
  llvm::Value *varCall = builder.CreateCall(
      var, {llvm::ConstantInt::get(i64, 1), llvm::ConstantInt::get(i64, 2),
            llvm::ConstantInt::get(i64, 3)});
  builder.CreateCall(sink, {varCall});
  builder.CreateRetVoid();
  llvm::Function *varDead = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, true),
      llvm::GlobalValue::InternalLinkage, "var_dead", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", varDead));
  builder.CreateRet(varDead->getArg(0));

  // 5) phi 合并结构体 call 结果，只 extract 字段 0。
  llvm::Function *pair2 = llvm::Function::Create(
      llvm::FunctionType::get(pairTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "pair2", module);
  builder.SetInsertPoint(llvm::BasicBlock::Create(context, "entry", pair2));
  llvm::Value *pv2 = llvm::Constant::getNullValue(pairTy);
  pv2 = builder.CreateInsertValue(pv2, llvm::ConstantInt::get(i64, 3), {0});
  pv2 = builder.CreateInsertValue(pv2, llvm::ConstantInt::get(i64, 4), {1});
  builder.CreateRet(pv2);
  llvm::Function *phiUser = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::InternalLinkage, "phi_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", phiUser);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", phiUser);
  llvm::BasicBlock *right = llvm::BasicBlock::Create(context, "right", phiUser);
  llvm::BasicBlock *merge = llvm::BasicBlock::Create(context, "merge", phiUser);
  builder.SetInsertPoint(entry);
  llvm::Value *p2 = builder.CreateCall(pair2, {});
  builder.CreateCondBr(
      builder.CreateICmpEQ(phiUser->getArg(0), llvm::ConstantInt::get(i64, 0)),
      left, right);
  builder.SetInsertPoint(left);
  builder.CreateBr(merge);
  builder.SetInsertPoint(right);
  builder.CreateBr(merge);
  builder.SetInsertPoint(merge);
  llvm::PHINode *phi = builder.CreatePHI(pairTy, 2);
  phi->addIncoming(p2, left);
  phi->addIncoming(p2, right);
  llvm::Value *phiField = builder.CreateExtractValue(phi, {0});
  builder.CreateCall(sink, {phiField});
  builder.CreateRetVoid();

  // 死 helper（在旧函数里仍有死 user，use_empty()==false）不应被误克隆进新函数。
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *ptr = llvm::PointerType::get(context, 0);
  auto *regGlobal = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage,
      llvm::ConstantInt::get(i64, 0), "R8");
  regGlobal->setMetadata(
      "notdec.register",
      llvm::MDNode::get(context, {llvm::MDString::get(context, "name=R8")}));
  llvm::Function *partialReadDecl = llvm::Function::Create(
      llvm::FunctionType::get(i24, {ptr, i64}, false),
      llvm::GlobalValue::ExternalLinkage, "notdec.partial_read.i64.i24",
      module);
  llvm::Function *deadHelperFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::InternalLinkage, "dead_helper_fn", module);
  builder.SetInsertPoint(
      llvm::BasicBlock::Create(context, "entry", deadHelperFn));
  llvm::Value *deadRead = builder.CreateCall(
      partialReadDecl, {regGlobal, llvm::ConstantInt::get(i64, 8)});
  llvm::Value *deadUse =
      builder.CreateAdd(deadRead, llvm::ConstantInt::get(i24, 1));
  (void)deadUse;
  builder.CreateCall(sink, {deadHelperFn->getArg(0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeInterfacePruningOptions options;
  notdec::bin2llvm::NativeInterfacePruningResult result =
      notdec::bin2llvm::analyzeNativeInterface(module, options);
  notdec::bin2llvm::NativeInterfaceMaterializeSummary summary =
      notdec::bin2llvm::materializeNativeInterfaces(module, result);

  bool ok = true;
  llvm::Function *newCallee = module.getFunction("callee");
  llvm::Function *newCaller = module.getFunction("caller");
  ok &= expect(newCallee != nullptr && newCallee->arg_size() == 1,
               "callee should keep only one param");
  ok &= expect(findCall(newCaller, "callee") != nullptr &&
                   findCall(newCaller, "callee")->arg_size() == 1,
               "caller call should drop the unused arg");
  llvm::CallInst *newCall1 = findCall(newCaller, "callee");
  llvm::MDNode *rebased =
      newCall1 == nullptr ? nullptr : newCall1->getMetadata("test.ref");
  ok &= expect(rebased != nullptr && rebased->getNumOperands() == 1,
               "cloned instruction keeps its metadata");
  if (rebased != nullptr && rebased->getNumOperands() == 1) {
    auto *valueMd =
        llvm::dyn_cast<llvm::ValueAsMetadata>(rebased->getOperand(0).get());
    ok &= expect(valueMd != nullptr &&
                     valueMd->getValue() == module.getFunction("callee"),
                 "cloned metadata points at the rebuilt function");
  }
  llvm::Function *newPair = module.getFunction("pair");
  llvm::Function *newPairUser = module.getFunction("pair_user");
  ok &= expect(newPair != nullptr && newPair->getReturnType() == i64,
               "pair should return a single i64");
  ok &= expect(findCall(newPairUser, "pair") != nullptr &&
                   findCall(newPairUser, "pair")->getType() == i64,
               "pair_user call should return i64");
  llvm::Function *newOuter = module.getFunction("outer");
  ok &= expect(newOuter != nullptr && newOuter->arg_size() == 1 &&
                   newOuter->getReturnType() == i64,
               "pinned outer keeps its signature");
  ok &= expect(findCall(newOuter, "inner") != nullptr &&
                   findCall(newOuter, "inner")->arg_size() == 1,
               "pinned body call should be rewritten");
  llvm::Function *newVar = module.getFunction("var");
  llvm::Function *newVarUser = module.getFunction("var_user");
  ok &= expect(newVar != nullptr && newVar->isVarArg() &&
                   newVar->arg_size() == 1,
               "vararg keeps fixed params");
  ok &= expect(findCall(newVarUser, "var") != nullptr &&
                   findCall(newVarUser, "var")->arg_size() == 3,
               "vararg tail args are preserved");
  llvm::Function *newVarDead = module.getFunction("var_dead");
  ok &= expect(newVarDead != nullptr && newVarDead->getReturnType()->isVoidTy(),
               "dead vararg return is pruned");
  llvm::Function *newPair2 = module.getFunction("pair2");
  llvm::Function *newPhiUser = module.getFunction("phi_user");
  ok &= expect(newPair2 != nullptr && newPair2->getReturnType() == i64,
               "pair2 return is pruned");
  ok &= expect(findCall(newPhiUser, "pair2") != nullptr &&
                   findCall(newPhiUser, "pair2")->getType() == i64,
               "phi user call returns i64");
  llvm::Function *newDeadHelperFn = module.getFunction("dead_helper_fn");
  ok &= expect(newDeadHelperFn != nullptr &&
                   findCall(newDeadHelperFn, "notdec.partial_read.i64.i24") ==
                       nullptr,
               "dead partial_read with dead user should not be cloned");
  ok &= expect(summary.ParamsRemoved >= 2 && summary.ReturnFieldsRemoved >= 3,
               "summary should count removals");
  std::string verifyError;
  llvm::raw_string_ostream stream(verifyError);
  if (llvm::verifyModule(module, &stream)) {
    std::cerr << "verify failed: " << verifyError << "\n";
    module.print(llvm::errs(), nullptr);
    return 1;
  }
  if (!ok) {
    module.print(llvm::errs(), nullptr);
    return 1;
  }
  std::cout << "native-interface-materialize-test: OK\n";
  return 0;
}
