#include "RegisterTestHarness.h"

#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "llvm/IR/Instructions.h"

namespace {

// 跨函数：callee 读 RDI、写 RAX；caller 用常量传参、用返回值。
// Phase 3 之后应该是 callee(i64) -> i64、caller() 用调用返回值。
bool testCrossFunctionInterface() {
  llvm::LLVMContext context;
  llvm::Module module("interface-cross-function", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *sink2 = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink2");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *input = loadRegister(calleeBuilder, rdi, "RDI", "input");
  calleeBuilder.CreateStore(input, sink);
  storeRegister(calleeBuilder, rax,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7),
                "RAX");
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  storeRegister(callerBuilder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 5),
                "RDI");
  callerBuilder.CreateCall(callee);
  llvm::Value *returned = loadRegister(callerBuilder, rax, "RAX", "returned");
  callerBuilder.CreateStore(returned, sink2);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PrintSummary = true;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  ok &= expect(summary.FunctionsRewritten >= 1,
               "no function interface was rewritten");
  ok &= expect(summary.CallsRewritten >= 1, "no call was rewritten");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived the interface rewrite");

  callee = module.getFunction("callee");
  caller = module.getFunction("caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "rewritten functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1, "callee does not take one argument");
    ok &= expect(callee->getReturnType()->isIntegerTy(64),
                 "callee does not return i64");
    ok &= expect(callee->getFunctionType()->getNumParams() == 1,
                 "callee type has the wrong parameter count");
  }
  if (caller != nullptr && callee != nullptr) {
    const llvm::CallBase *call = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (const auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (cb->getCalledFunction() == callee) {
          call = cb;
        }
      }
    }
    ok &= expect(call != nullptr, "caller does not call the rewritten callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     llvm::isa<llvm::ConstantInt>(call->getArgOperand(0)),
                 "call argument was not rewritten to the constant");
  }
  ok &= expect(!module.getFunction("notdec.reg.entry.i64"),
               "entry boundary declaration survived");
  return ok && verifyOk(module, "module failed verifier after interface rewrite");
}

// 外部调用没有接口 shape：call_in/call_out 落寄存器写/读，语义保留。
bool testExternalCallKeepsRegisterInterface() {
  llvm::LLVMContext context;
  llvm::Module module("interface-external", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_callee", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 9),
                "RDI");
  builder.CreateCall(external);
  llvm::Value *returned = loadRegister(builder, rax, "RAX", "returned");
  builder.CreateStore(returned, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = true;
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived around the external call");
  // 函数体被搬到了新的 Function 对象里。
  caller = module.getFunction("external_caller");
  ok &= expect(caller != nullptr, "rewritten external caller is missing");
  if (caller == nullptr) {
    return false;
  }
  ok &= expect(!module.getFunction("notdec.reg.call_in.i64"),
               "call_in declaration survived");
  // 外部调用前的实参与调用后的寄存器状态必须仍然可见。
  bool sawCall = false;
  bool sawRegisterWrite = false;
  bool sawRegisterRead = false;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    if (const auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (cb->getCalledFunction() == external) {
        sawCall = true;
      }
    }
    if (llvm::isa<llvm::StoreInst>(inst)) {
      sawRegisterWrite = true;
    }
    if (llvm::isa<llvm::LoadInst>(inst)) {
      sawRegisterRead = true;
    }
  }
  ok &= expect(sawCall, "external call disappeared");
  ok &= expect(sawRegisterWrite, "external call arguments were not materialized");
  ok &= expect(sawRegisterRead, "external call clobber was not materialized");
  return ok && verifyOk(module, "module failed verifier after external rewrite");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testCrossFunctionInterface();
  ok &= testExternalCallKeepsRegisterInterface();
  return ok ? 0 : 1;
}
