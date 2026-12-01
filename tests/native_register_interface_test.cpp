#include "RegisterTestHarness.h"

#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "llvm/IR/Instructions.h"

namespace {

bool instructionTouchesRegister(const llvm::Instruction &inst,
                                llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return false;
  }
  if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
    return load->getPointerOperand()->stripPointerCasts() == global;
  }
  if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
    return store->getPointerOperand()->stripPointerCasts() == global;
  }
  if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
    if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> partial =
            notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
      return partial->Global == global;
    }
    if (std::optional<notdec::bin2llvm::NativeRegisterPartialWriteInfo> partial =
            notdec::bin2llvm::parseNativeRegisterPartialWrite(*call)) {
      return partial->Global == global;
    }
  }
  return false;
}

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

// i386 cdecl：内部函数读 [ESP+4]，调用者把实参写进 notdec_stack.native 的
// 传出栈参数槽。接口重建必须把内部栈形参、已知外部 malloc/fwrite 的栈实参
// 都从帧槽读出来，并且不能在读取前把传出槽 store 当死保存删掉。
bool testI386StackParameters() {
  llvm::LLVMContext context;
  llvm::Module module("interface-i386-stack", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp =
      createRegisterGlobal(module, "ESP", i32, 0, 4);
  llvm::GlobalVariable *eax =
      createRegisterGlobal(module, "EAX", i32, 0, 4);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "stack_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *espValue = calleeBuilder.CreateLoad(i32, esp, "ESP.entry");
  llvm::Value *argAddress = calleeBuilder.CreateAdd(
      espValue, llvm::ConstantInt::get(i32, 4), "stack.arg.address");
  llvm::Value *argPointer =
      calleeBuilder.CreateIntToPtr(argAddress, calleeBuilder.getPtrTy());
  llvm::Value *stackArg =
      calleeBuilder.CreateLoad(i32, argPointer, "stack.arg.load");
  calleeBuilder.CreateStore(stackArg, sink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "stack_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::AllocaInst *callerFrame = callerBuilder.CreateAlloca(
      llvm::ArrayType::get(callerBuilder.getInt8Ty(), 16), nullptr,
      "notdec_stack.native");
  callerBuilder.CreateCall(keep, {callerFrame});
  llvm::Value *callerSlot = callerBuilder.CreateInBoundsGEP(
      callerFrame->getAllocatedType(), callerFrame,
      {callerBuilder.getInt64(0), callerBuilder.getInt64(0)}, "outgoing.slot");
  callerBuilder.CreateStore(llvm::ConstantInt::get(i32, 42), callerSlot);
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  llvm::Function *mallocDecl = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "malloc", module);
  llvm::Function *fwriteDecl = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "fwrite", module);

  llvm::Function *externalCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "stack_external_caller",
      module);
  llvm::BasicBlock *externalEntry =
      llvm::BasicBlock::Create(context, "entry", externalCaller);
  llvm::IRBuilder<> externalBuilder(externalEntry);
  llvm::AllocaInst *externalFrame = externalBuilder.CreateAlloca(
      llvm::ArrayType::get(externalBuilder.getInt8Ty(), 32), nullptr,
      "notdec_stack.native");
  externalBuilder.CreateCall(keep, {externalFrame});
  auto frameSlot = [&](uint64_t offset) {
    return externalBuilder.CreateInBoundsGEP(
        externalFrame->getAllocatedType(), externalFrame,
        {externalBuilder.getInt64(0), externalBuilder.getInt64(offset)},
        "stack.arg.slot");
  };
  externalBuilder.CreateStore(llvm::ConstantInt::get(i32, 24), frameSlot(0));
  externalBuilder.CreateCall(mallocDecl);
  llvm::Value *mallocReturn = notdec::bin2llvm::createNativeRegisterBoundary(
      externalBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut,
      eax, i32, 32, 0, llvm::ConstantInt::get(i32, 0), "EAX.call_out");
  externalBuilder.CreateStore(mallocReturn, sink);
  externalBuilder.CreateStore(llvm::ConstantInt::get(i32, 11), frameSlot(0));
  externalBuilder.CreateStore(llvm::ConstantInt::get(i32, 22), frameSlot(4));
  externalBuilder.CreateStore(llvm::ConstantInt::get(i32, 33), frameSlot(8));
  externalBuilder.CreateStore(llvm::ConstantInt::get(i32, 44), frameSlot(12));
  externalBuilder.CreateCall(fwriteDecl);
  externalBuilder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "i386 stack test left boundary nodes");
  callee = module.getFunction("stack_callee");
  caller = module.getFunction("stack_caller");
  externalCaller = module.getFunction("stack_external_caller");
  ok &= expect(callee != nullptr && caller != nullptr &&
                   externalCaller != nullptr,
               "i386 stack test functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1,
                 "internal stack parameter was not added");
    if (callee->arg_size() == 1) {
      ok &= expect(callee->getArg(0)->getType()->isIntegerTy(32),
                   "internal stack parameter is not i32");
      ok &= expect(callee->getArg(0)->getName() == "stack+4.arg",
                   "internal stack parameter has the wrong name");
    }
    ok &= expect(!hasRegisterLoad(*callee, "ESP"),
                 "rewritten stack callee still reads ESP");
  }
  if (caller != nullptr && callee != nullptr) {
    const llvm::CallBase *call = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (const auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst);
          cb != nullptr && cb->getCalledFunction() == callee) {
        call = cb;
      }
    }
    ok &= expect(call != nullptr, "internal stack call disappeared");
    if (call != nullptr) {
      const auto *argument =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      ok &= expect(call->arg_size() == 1 && argument != nullptr &&
                       argument->getZExtValue() == 42,
                   "internal stack argument was not read from the frame slot");
    }
  }
  if (externalCaller != nullptr) {
    const llvm::CallBase *mallocCall = nullptr;
    const llvm::CallBase *fwriteCall = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*externalCaller)) {
      const auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (cb == nullptr || cb->getCalledFunction() == nullptr) {
        continue;
      }
      if (cb->getCalledFunction()->getName() == "malloc") {
        mallocCall = cb;
      } else if (cb->getCalledFunction()->getName() == "fwrite") {
        fwriteCall = cb;
      }
    }
    llvm::Function *malloc = module.getFunction("malloc");
    llvm::Function *fwrite = module.getFunction("fwrite");
    ok &= expect(malloc != nullptr && malloc->getFunctionType()->getNumParams() == 1 &&
                     malloc->getReturnType()->isIntegerTy(32),
                 "malloc did not become i32(i32) on i386");
    ok &= expect(fwrite != nullptr &&
                     fwrite->getFunctionType()->getNumParams() == 4,
                 "fwrite did not get its four i386 stack parameters");
    ok &= expect(mallocCall != nullptr && mallocCall->arg_size() == 1 &&
                     llvm::isa<llvm::ConstantInt>(mallocCall->getArgOperand(0)) &&
                     llvm::cast<llvm::ConstantInt>(mallocCall->getArgOperand(0))
                             ->getZExtValue() == 24,
                 "malloc stack argument was not read from the frame");
    if (fwriteCall != nullptr && fwriteCall->arg_size() == 4) {
      uint64_t expected[] = {11, 22, 33, 44};
      for (unsigned index = 0; index < 4; ++index) {
        const auto *argument = llvm::dyn_cast<llvm::ConstantInt>(
            fwriteCall->getArgOperand(index));
        ok &= expect(argument != nullptr &&
                         argument->getZExtValue() == expected[index],
                     "fwrite stack argument was not preserved");
      }
    } else {
      ok &= expect(false, "fwrite call does not have four arguments");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after i386 stack parameters");
}

// 间接调用（函数指针）按逐调用点输入证据和观察到的 ABI 返回类型化：
// `store @RDI 9; call void %fp(); load @RAX` 应变成 `call i64 %fp(i64 9)`，
// 调用返回值直接接到原来的 RAX 使用者，不再落 call_in 寄存器写 / clobber_read。
bool testIndirectCallIsTypedFromEvidence() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-typed", context);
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
  auto *fnptr = new llvm::GlobalVariable(
      module, llvm::PointerType::get(context, 0), false,
      llvm::GlobalValue::InternalLinkage, external, "indirect_target");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 9),
                "RDI");
  llvm::Value *target = builder.CreateLoad(fnptr->getValueType(), fnptr);
  llvm::CallInst *indirectCall = builder.CreateCall(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      target);
  llvm::Value *returned = loadRegister(builder, rax, "RAX", "returned");
  builder.CreateStore(returned, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("external_caller");
  ok &= expect(caller != nullptr, "rewritten external caller is missing");
  if (caller == nullptr) {
    return false;
  }
  llvm::CallBase *typedCall = nullptr;
  const llvm::StoreInst *stored = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() == nullptr &&
          !notdec::bin2llvm::parseNativeRegisterBoundary(*call).has_value()) {
        typedCall = const_cast<llvm::CallBase *>(call);
      }
    }
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand() == sink) {
        stored = store;
      }
    }
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rax),
                 "indirect call kept a register read/write");
  }
  ok &= expect(typedCall != nullptr, "indirect call disappeared");
  if (typedCall != nullptr) {
    ok &= expect(typedCall->getFunctionType()->getReturnType()->isIntegerTy(64),
                 "indirect call did not return i64");
    ok &= expect(typedCall->arg_size() == 1,
                 "indirect call did not take exactly one argument");
    if (typedCall->arg_size() == 1) {
      const auto *argument =
          llvm::dyn_cast<llvm::ConstantInt>(typedCall->getArgOperand(0));
      ok &= expect(argument != nullptr && argument->getZExtValue() == 9,
                   "indirect call argument was not the RDI constant");
    }
  }
  ok &= expect(stored != nullptr, "post-call value was not stored");
  if (stored != nullptr && typedCall != nullptr) {
    ok &= expect(stored->getValueOperand() == typedCall,
                 "stored value does not come from the indirect call");
  }
  return ok && verifyOk(module, "module failed verifier after indirect typing");
}


// 窄形参：入口节点对 GPR 是整宽 64 位，形参被被观察位收窄成 i32。重建后
// 形参必须真的接上入口节点（不能再落一条整宽寄存器读）。
bool testNarrowParameterConnects() {
  llvm::LLVMContext context;
  llvm::Module module("interface-narrow-param", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink32");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "narrow_callee", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *input = loadRegister(builder, rdi, "RDI", "input");
  llvm::Value *low = builder.CreateTrunc(input, llvm::Type::getInt32Ty(context));
  builder.CreateStore(low, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("narrow_callee");
  ok &= expect(callee != nullptr, "narrow callee missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(32),
                 "narrow callee does not take one i32 parameter");
    unsigned uses = 0;
    for (llvm::User *user : callee->getArg(0)->users()) {
      if (llvm::isa<llvm::Instruction>(user)) {
        ++uses;
      }
    }
    ok &= expect(uses != 0, "narrow parameter has no uses in the body");
  }
  for (const llvm::Instruction &inst : llvm::instructions(*callee)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      ok &= expect(!llvm::isa<llvm::GlobalVariable>(load->getPointerOperand()),
                   "narrow parameter degraded to a register read");
    }
  }
  return ok && verifyOk(module, "module failed verifier after narrow parameter");
}

// 部分写透传：callee 只写 RDI 低 8 位，call_out 的高 56 位必须复用 pre，
// 不能落成调用后寄存器读。
bool testPartialWriteThroughBitsUsePre() {
  llvm::LLVMContext context;
  llvm::Module module("interface-through-bits", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink64");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "partial_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> cb(calleeEntry);
  llvm::Function *partialWrite = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, rdi->getType(), llvm::Type::getInt8Ty(context), 64, 8);
  cb.CreateCall(partialWrite,
                {rdi,
                 llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0xAB),
                 cb.getInt64(0)});
  cb.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "partial_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> b(callerEntry);
  storeRegister(b, rdi, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 5),
                "RDI");
  b.CreateCall(callee);
  llvm::Value *after = loadRegister(b, rdi, "RDI", "after");
  b.CreateStore(after, sink);
  b.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("partial_caller");
  ok &= expect(caller != nullptr, "partial caller missing");
  if (caller != nullptr) {
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
          call != nullptr &&
          call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName().starts_with(
              "notdec.partial_read")) {
        ok &= expect(false, "through bits degraded to a register read");
      }
    }
    bool stored = false;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand() == sink) {
          stored = true;
        }
      }
    }
    ok &= expect(stored, "caller lost the stored post-call value");
  }
  return ok && verifyOk(module, "module failed verifier after through bits");
}

// 跨块下沉回归：前驱块里的 call 产生返回值，只在条件分支的一个后继块里读
// 寄存器。call_out 即使被 InstCombine/SimplifyCFG 搬到后继块，也必须按
// callsiteId 找回调用点，用调用返回值替换，而不是落 clobber_read。
bool testCallOutSinksToSuccessorBlock() {
  llvm::LLVMContext context;
  llvm::Module module("interface-callout-sink", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink64");

  auto *randomType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  (void)llvm::Function::Create(randomType, llvm::GlobalValue::ExternalLinkage,
                               "random", module);

  auto *conditional = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "conditional");
  auto *mainType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *main = llvm::Function::Create(
      mainType, llvm::GlobalValue::ExternalLinkage, "sunk_call_main", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", main);
  llvm::BasicBlock *use = llvm::BasicBlock::Create(context, "use", main);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", main);
  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *randomValue =
      entryBuilder.CreateCall(randomType, module.getFunction("random"));
  (void)randomValue;
  llvm::Value *condition = entryBuilder.CreateLoad(
      llvm::Type::getInt1Ty(context), conditional, "condition");
  entryBuilder.CreateCondBr(condition, use, exit);

  llvm::IRBuilder<> useBuilder(use);
  llvm::Value *after = loadRegister(useBuilder, rax, "RAX", "rax.after");
  llvm::Value *remainder = useBuilder.CreateSRem(
      after, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 100),
      "remainder");
  useBuilder.CreateStore(remainder, sink);
  useBuilder.CreateBr(exit);

  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  main = module.getFunction("sunk_call_main");
  ok &= expect(main != nullptr, "sunk call main function is missing");
  if (main == nullptr) {
    return false;
  }
  llvm::CallBase *randomCall = nullptr;
  llvm::StoreInst *stored = nullptr;
  bool sawClobberRead = false;
  for (const llvm::Instruction &inst : llvm::instructions(*main)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && callee->getName() == "random") {
        randomCall = const_cast<llvm::CallBase *>(call);
      }
      if (callee != nullptr &&
          callee->getName().starts_with("notdec.partial_read")) {
        sawClobberRead = true;
      }
    }
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand() == sink) {
        stored = const_cast<llvm::StoreInst *>(store);
      }
    }
  }
  ok &= expect(randomCall != nullptr, "random call disappeared");
  ok &= expect(!sawClobberRead, "sunk call_out degraded to a register read");
  ok &= expect(stored != nullptr, "post-call value was not stored");
  if (stored != nullptr) {
    llvm::Value *value = stored->getValueOperand();
    auto *remainder = llvm::dyn_cast<llvm::BinaryOperator>(value);
    ok &= expect(remainder != nullptr &&
                     remainder->getOpcode() == llvm::Instruction::SRem,
                 "stored value is not the expected srem");
    if (remainder != nullptr && randomCall != nullptr) {
      llvm::Value *operand = remainder->getOperand(0);
      while (auto *cast = llvm::dyn_cast<llvm::CastInst>(operand)) {
        operand = cast->getOperand(0);
      }
      ok &= expect(operand == randomCall,
                   "srem input does not come directly from the call return");
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*main)) {
    ok &= expect(notdec::bin2llvm::getNativeRegisterCallsiteId(inst) == 0,
                 "temporary callsite metadata survived finalize");
  }
  return ok && verifyOk(module, "module failed verifier after sunk call_out");
}


// 序言把 RDI 存进 native 帧槽，随后覆盖 RDI，跨块再把帧槽读回来当地址用。
// forwardCrossBlockSaves 会把跨块 reload 前向成序言处的入口 load 并删掉保存
// store；消费点处 RDI 已经被覆盖，但 ValueOrigin 仍证明这个 SSA 值就是入口
// 值，summary 必须把 RDI 记成 MayUseEntry，接口才能恢复成 i64 %RDI.arg。
// 同一函数里 RBX 只做 callee-saved 的保存/恢复，不能因此产生形参或寄存器读。
bool testPrologueReloadAfterClobberKeepsEntryParam() {
  llvm::LLVMContext context;
  llvm::Module module("interface-prologue-reload-clobber", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "prologue_reload", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *middle =
      llvm::BasicBlock::Create(context, "middle", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  auto *frameType = llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 64);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *rdiSlot = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), frame,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 8), "rdi.slot");
  llvm::Value *rbxSlot = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), frame,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 24), "rbx.slot");
  llvm::Value *entryRdi = loadRegister(builder, rdi, "RDI", "entry.rdi");
  builder.CreateStore(entryRdi, rdiSlot);
  // 覆盖入口 RDI：跨块重载之后，消费点的 MayBeEntry 已经不含 RDI。
  storeRegister(
      builder, rdi,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0), "RDI");
  builder.CreateBr(middle);

  builder.SetInsertPoint(middle);
  llvm::Value *entryRbx = loadRegister(builder, rbx, "RBX", "entry.rbx");
  builder.CreateStore(entryRbx, rbxSlot);
  llvm::LoadInst *reload =
      builder.CreateLoad(llvm::Type::getInt64Ty(context), rdiSlot, "reload.rdi");
  llvm::Value *address = builder.CreateIntToPtr(reload, builder.getPtrTy());
  llvm::Value *loaded = builder.CreateLoad(builder.getInt64Ty(), address);
  builder.CreateStore(loaded, sink);
  builder.CreateBr(exit);

  builder.SetInsertPoint(exit);
  llvm::LoadInst *rbxReload =
      builder.CreateLoad(llvm::Type::getInt64Ty(context), rbxSlot, "reload.rbx");
  storeRegister(builder, rbx, rbxReload, "RBX");
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  function = module.getFunction("prologue_reload");
  bool ok = expect(function != nullptr, "rewritten function is missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(function->arg_size() == 1,
               "RDI entry value was not recovered as one parameter");
  if (function->arg_size() == 1) {
    llvm::Argument *arg = function->getArg(0);
    ok &= expect(arg->getType()->isIntegerTy(64),
                 "recovered parameter is not i64");
    ok &= expect(arg->getName() == "RDI.arg",
                 "recovered parameter is not RDI.arg");
  }
  // 入口 load 已被形参替换；不能残留 RDI.entry.gap_read。
  ok &= expect(!hasRegisterLoad(*function, "RDI"),
               "RDI.entry.gap_read survived the interface rewrite");
  // callee-saved RBX 只有保存/恢复：既不能进形参，也不能留下寄存器读。
  for (const llvm::Argument &arg : function->args()) {
    ok &= expect(arg.getName() != "RBX.arg",
                 "callee-saved RBX save/restore became a parameter");
  }
  ok &= expect(!hasRegisterLoad(*function, "RBX"),
               "callee-saved RBX save/restore left a register read");
  ok &= expect(!hasRegisterStore(*function, "RBX"),
               "callee-saved RBX save/restore left a register write");
  return ok &&
         verifyOk(module, "module failed verifier after prologue reload test");
}


// 多调用点未知外部：一个点只写 RDI，另一个点写 RDI/RSI 和非浮点 XMM0。
// 非浮点 XMM0 是整数打包写，不能算浮点参数证据；inferExternalCallShapes
// 应把声明收成“固定 1 参 + vararg”，逐点保持 1/2 个实参，绝不能对所有
// 调用点取 max 或把 14 个 ABI 证据槽全塞进去。
bool testUnknownExternalMultiCallsiteDoesNotInflate() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unknown-multi-callsite", context);
  attachTestIntegerAndFloatVarArgAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *xmm0 = createRegisterGlobal(module, "XMM0_Qa");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "multi_site_external",
      module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "multi_site_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1),
                "RDI");
  builder.CreateCall(external);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 2),
                "RDI");
  storeRegister(builder, rsi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 3),
                "RSI");
  storeRegister(builder, xmm0,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                       0x3ff0000000000000ULL),
                "XMM0_Qa");
  builder.CreateCall(external);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  external = module.getFunction("multi_site_external");
  caller = module.getFunction("multi_site_caller");
  ok &= expect(external != nullptr && caller != nullptr,
               "multi-callsite external declaration/caller is missing");
  if (external == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(external->isVarArg(),
               "multi-callsite unknown external was not modeled as vararg");
  ok &= expect(external->getFunctionType()->getNumParams() == 1,
               "multi-callsite unknown external inflated the fixed prefix");
  std::vector<unsigned> argCounts;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == external) {
      argCounts.push_back(call->arg_size());
    }
  }
  std::sort(argCounts.begin(), argCounts.end());
  ok &= expect(argCounts == std::vector<unsigned>({1u, 2u}),
               "per-callsite vararg tails were not preserved exactly");
  return ok &&
         verifyOk(module, "module failed verifier after multi-callsite test");
}

// 调用后没有任何被观察的 RAX/XMM0：Demand.ExternalReturn 为空，不能凭空
// 生成整型+浮点返回（{ i64, double }）。
bool testUnobservedExternalReturnStaysVoid() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unobserved-return", context);
  attachMultiOutputTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "unobserved_only", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "unobserved_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7),
                "RDI");
  builder.CreateCall(external);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  external = module.getFunction("unobserved_only");
  ok &= expect(external != nullptr, "unobserved external declaration missing");
  if (external != nullptr) {
    ok &= expect(external->getReturnType()->isVoidTy(),
                 "unobserved ABI output became an external return");
  }
  return ok && verifyOk(module,
                        "module failed verifier after unobserved return test");
}

// open(path, 0)：RDX 只是未触碰的入口值，不是第 3 个变参。声明固定 2 参
// + vararg，调用点只传 2 个实参，且 caller 里不能残留 RDX 寄存器读。
bool testKnownVarArgOpenDoesNotPassUntouchedEntry() {
  llvm::LLVMContext context;
  llvm::Module module("interface-open-vararg", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDX");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *open = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "open", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "open_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x1000),
                "RDI");
  storeRegister(builder, rsi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0),
                "RSI");
  builder.CreateCall(open);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  open = module.getFunction("open");
  caller = module.getFunction("open_caller");
  ok &= expect(open != nullptr && caller != nullptr,
               "open declaration/caller is missing");
  if (open == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(open->isVarArg(), "open was not rewritten as vararg");
  ok &= expect(open->getFunctionType()->getNumParams() == 2,
               "open fixed parameter count is not 2");
  const llvm::CallBase *openCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == open) {
      openCall = call;
      break;
    }
  }
  ok &= expect(openCall != nullptr, "open call disappeared");
  ok &= expect(openCall != nullptr && openCall->arg_size() == 2,
               "open(path, 0) grew a third vararg from untouched RDX");
  ok &= expect(!hasRegisterLoad(*caller, "RDX"),
               "untouched RDX left a register read");
  return ok && verifyOk(module, "module failed verifier after open vararg test");
}


// SimplifyCFG 会克隆含 call + call_in 的基本块，克隆体保留相同的
// !notdec.callsite id。同一函数内因此可能有两个共享 id 的调用点。调用点归属
// 必须按基本块解析：每个 call 只能用自己块里的 call_in，不能把兄弟块的值
// 拼进来（否则会造出跨块 use，verifier 直接失败）。
bool testDuplicateCallsiteIdInSiblingBlocks() {
  llvm::LLVMContext context;
  llvm::Module module("interface-duplicate-callsite-id", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *sinkRdi = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "dup_sink_rdi");
  auto *sinkRsi = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "dup_sink_rsi");

  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dup_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *rdiIn = notdec::bin2llvm::createNativeRegisterBoundary(
      calleeBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
      i64Type, 64, 0, nullptr, "RDI.entry");
  llvm::Value *rsiIn = notdec::bin2llvm::createNativeRegisterBoundary(
      calleeBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
      i64Type, 64, 0, nullptr, "RSI.entry");
  calleeBuilder.CreateStore(rdiIn, sinkRdi);
  calleeBuilder.CreateStore(rsiIn, sinkRsi);
  calleeBuilder.CreateRetVoid();

  auto *conditional = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "dup_which");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dup_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", caller);
  llvm::BasicBlock *right = llvm::BasicBlock::Create(context, "right", caller);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", caller);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(entryBuilder.CreateLoad(
                                llvm::Type::getInt1Ty(context), conditional,
                                "which"),
                            left, right);

  auto emitCall = [&](llvm::BasicBlock *block, int64_t rdiValue,
                      int64_t rsiValue) {
    llvm::IRBuilder<> builder(block);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, rdiValue),
        "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, rsiValue),
        "RSI.call_in", 1);
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateBr(exit);
  };
  emitCall(left, 11, 22);
  emitCall(right, 33, 44);

  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("dup_callee");
  caller = module.getFunction("dup_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "duplicate-callsite callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->getFunctionType()->getNumParams() == 2,
               "duplicate-callsite callee does not take two arguments");

  std::map<std::string, std::vector<int64_t>> argsByBlock;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr || call->getCalledFunction() != callee) {
      continue;
    }
    for (const llvm::Use &argument : call->args()) {
      const auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(argument.get());
      if (constant == nullptr) {
        continue;
      }
      argsByBlock[call->getParent()->getName().str()].push_back(
          constant->getSExtValue());
    }
  }
  auto expectArgs = [&](const char *blockName,
                        std::initializer_list<int64_t> expected) {
    auto it = argsByBlock.find(blockName);
    if (it == argsByBlock.end() ||
        it->second.size() != expected.size()) {
      std::cerr << "block " << blockName
                << " did not get its own call_in arguments\n";
      return false;
    }
    return std::equal(it->second.begin(), it->second.end(), expected.begin(),
                      expected.end());
  };
  ok &= expectArgs("left", {11, 22});
  ok &= expectArgs("right", {33, 44});
  return ok &&
         verifyOk(module,
                  "module failed verifier after duplicate-callsite test");
}

// 地址被取走的内部函数：直接调用点和函数指针全局都必须切到同一套类型化 ABI，
// 不能再保留读 @RDI / 写 @RAX 的寄存器接口 thunk。
bool testAddressTakenFunctionIsRetypedWithoutThunk() {
  llvm::LLVMContext context;
  llvm::Module module("interface-address-taken", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *directSink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "direct_sink");
  auto *indirectSink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "indirect_sink");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "addr_target", module);
  llvm::BasicBlock *targetEntry =
      llvm::BasicBlock::Create(context, "entry", target);
  llvm::IRBuilder<> targetBuilder(targetEntry);
  llvm::Value *incoming =
      loadRegister(targetBuilder, rdi, "RDI", "addr_target.input");
  llvm::Value *sum = targetBuilder.CreateAdd(
      incoming, llvm::ConstantInt::get(i64Type, 1), "addr_target.sum");
  storeRegister(targetBuilder, rax, sum, "RAX");
  targetBuilder.CreateRetVoid();

  auto *fnptr = new llvm::GlobalVariable(
      module, llvm::PointerType::get(context, 0), false,
      llvm::GlobalValue::InternalLinkage, target, "addr_target_ptr");
  auto *addressInt = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantExpr::getPtrToInt(target, i64Type), "addr_target_int");

  llvm::Function *directCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "addr_direct_caller",
      module);
  llvm::IRBuilder<> directBuilder(
      llvm::BasicBlock::Create(context, "entry", directCaller));
  storeRegister(directBuilder, rdi, llvm::ConstantInt::get(i64Type, 7), "RDI");
  directBuilder.CreateCall(target);
  llvm::Value *directReturn =
      loadRegister(directBuilder, rax, "RAX", "direct.return");
  directBuilder.CreateStore(directReturn, directSink);
  directBuilder.CreateRetVoid();

  llvm::Function *indirectCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "addr_indirect_caller",
      module);
  llvm::IRBuilder<> indirectBuilder(
      llvm::BasicBlock::Create(context, "entry", indirectCaller));
  storeRegister(indirectBuilder, rdi, llvm::ConstantInt::get(i64Type, 41),
                "RDI");
  llvm::Value *pointer =
      indirectBuilder.CreateLoad(fnptr->getValueType(), fnptr, "addr_target.fp");
  indirectBuilder.CreateCall(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      pointer);
  llvm::Value *indirectReturn =
      loadRegister(indirectBuilder, rax, "RAX", "indirect.return");
  indirectBuilder.CreateStore(indirectReturn, indirectSink);
  indirectBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  target = module.getFunction("addr_target");
  directCaller = module.getFunction("addr_direct_caller");
  indirectCaller = module.getFunction("addr_indirect_caller");
  ok &= expect(target != nullptr && directCaller != nullptr &&
                   indirectCaller != nullptr,
               "address-taken target/callers are missing");
  if (target == nullptr || directCaller == nullptr ||
      indirectCaller == nullptr) {
    return false;
  }
  ok &= expect(target->getMetadata("notdec.register.thunk") == nullptr,
               "register-interface thunk marker survived");
  ok &= expect(module.getFunction("0") == nullptr,
               "register-interface thunk function survived");
  ok &= expect(target->arg_size() == 1, "address-taken target has no RDI arg");
  ok &= expect(target->getReturnType()->isIntegerTy(64),
               "address-taken target does not return RAX as i64");
  ok &= expect(fnptr->getInitializer() == target,
               "function pointer global was not retargeted to the typed function");
  auto *addressExpr =
      llvm::dyn_cast<llvm::ConstantExpr>(addressInt->getInitializer());
  ok &= expect(addressExpr != nullptr &&
                   addressExpr->getOpcode() == llvm::Instruction::PtrToInt &&
                   addressExpr->getOperand(0)->stripPointerCasts() == target,
               "ptrtoint function address constant was not rebuilt");

  const llvm::CallBase *directCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*directCaller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == target) {
      directCall = call;
    }
  }
  ok &= expect(directCall != nullptr,
               "direct call to the retyped function disappeared");
  ok &= expect(directCall != nullptr &&
                   directCall->getFunctionType() == target->getFunctionType() &&
                   directCall->arg_size() == 1,
               "direct call does not use the typed function interface");
  ok &= expect(!hasRegisterLoad(*directCaller, "RDI") &&
                   !hasRegisterLoad(*directCaller, "RAX") &&
                   !hasRegisterStore(*directCaller, "RDI") &&
                   !hasRegisterStore(*directCaller, "RAX"),
               "direct call kept a register interface read/write");

  const llvm::CallBase *indirectCall = nullptr;
  const llvm::StoreInst *stored = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*indirectCaller)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() == nullptr) {
        indirectCall = call;
      }
    }
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand() == indirectSink) {
        stored = store;
      }
    }
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rax),
                 "indirect call kept a register interface read/write");
  }
  ok &= expect(indirectCall != nullptr, "indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->getFunctionType() == target->getFunctionType(),
                 "indirect call type differs from the address-taken target");
    ok &= expect(indirectCall->arg_size() == 1,
                 "indirect call did not pass the RDI argument");
  }
  ok &= expect(stored != nullptr && indirectCall != nullptr &&
                   stored->getValueOperand() == indirectCall,
               "indirect call return was not connected to its RAX user");
  return ok &&
         verifyOk(module,
                  "module failed verifier after address-taken retyping");
}

// 无输入证据、无可观察返回的间接调用必须保持 0 参 void，不能退回 14 个 ABI
// 证据槽。
bool testIndirectCallWithoutEvidenceStaysZeroArg() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-zero-arg", context);
  attachTestAbi(module);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "zero_arg_target", module);
  llvm::IRBuilder<> targetBuilder(
      llvm::BasicBlock::Create(context, "entry", target));
  targetBuilder.CreateRetVoid();
  auto *fnptr = new llvm::GlobalVariable(
      module, llvm::PointerType::get(context, 0), false,
      llvm::GlobalValue::InternalLinkage, target, "zero_arg_target_ptr");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "zero_arg_caller", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Value *pointer =
      builder.CreateLoad(fnptr->getValueType(), fnptr, "zero_arg.fp");
  builder.CreateCall(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      pointer);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("zero_arg_caller");
  ok &= expect(caller != nullptr, "zero-arg caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == nullptr) {
      indirectCall = call;
    }
  }
  ok &= expect(indirectCall != nullptr, "zero-arg indirect call disappeared");
  ok &= expect(indirectCall != nullptr && indirectCall->arg_size() == 0 &&
                   indirectCall->getType()->isVoidTy(),
               "zero-arg indirect call grew arguments or a return value");
  ok &= expect(summary.CallInNodes == 0,
               "zero-arg indirect call emitted call_in register writes");
  return ok && verifyOk(module,
                        "module failed verifier after zero-arg indirect call");
}

// 间接尾调用的返回通道：尾调用返回后直接回到 caller 的调用者，所以调用点
// 必须继承 forwarder 的 ABI 返回槽（RAX），类型化成 `tail call i64 %fp()`，
// 不能落成 RAX clobber_read。
bool testIndirectTailCallInheritsReturnSlots() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-tail", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "tail_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "tail_target", module);
  auto *fnptr = new llvm::GlobalVariable(
      module, llvm::PointerType::get(context, 0), false,
      llvm::GlobalValue::InternalLinkage, target, "tail_target_ptr");

  llvm::Function *forwarder = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tail_forwarder", module);
  llvm::IRBuilder<> forwardBuilder(
      llvm::BasicBlock::Create(context, "entry", forwarder));
  llvm::Value *pointer =
      forwardBuilder.CreateLoad(fnptr->getValueType(), fnptr, "tail.fp");
  llvm::CallInst *tailCall = forwardBuilder.CreateCall(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      pointer);
  tailCall->setTailCall(true);
  forwardBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tail_caller", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  callerBuilder.CreateCall(forwarder);
  llvm::Value *returned =
      loadRegister(callerBuilder, rax, "RAX", "tail.return");
  callerBuilder.CreateStore(returned, sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  forwarder = module.getFunction("tail_forwarder");
  caller = module.getFunction("tail_caller");
  ok &= expect(forwarder != nullptr && caller != nullptr,
               "tail forwarder/caller are missing");
  if (forwarder == nullptr || caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectTailCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*forwarder)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == nullptr) {
      indirectTailCall = call;
    }
  }
  ok &= expect(indirectTailCall != nullptr,
               "indirect tail call disappeared");
  if (indirectTailCall != nullptr) {
    ok &= expect(indirectTailCall->isTailCall(),
                 "typed indirect call lost its tail-call marker");
    ok &= expect(indirectTailCall->getFunctionType()->getReturnType()
                     ->isIntegerTy(64),
                 "indirect tail call did not inherit the RAX return slot");
  }
  ok &= expect(!hasRegisterLoad(*forwarder, "RAX"),
               "indirect tail call degraded to an RAX register read");
  ok &= expect(!hasRegisterLoad(*caller, "RAX"),
               "tail call return was not propagated to the caller");
  const llvm::StoreInst *stored = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand() == sink) {
        stored = store;
      }
    }
  }
  ok &= expect(stored != nullptr, "tail call result was not stored");
  if (stored != nullptr) {
    const llvm::Value *value = stored->getValueOperand();
    ok &= expect(llvm::isa<llvm::CallBase>(value),
                 "stored tail result does not come from a typed call");
  }
  return ok && verifyOk(module,
                        "module failed verifier after indirect tail call");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testCrossFunctionInterface();
  ok &= testI386StackParameters();
  ok &= testIndirectCallIsTypedFromEvidence();
  ok &= testAddressTakenFunctionIsRetypedWithoutThunk();
  ok &= testIndirectCallWithoutEvidenceStaysZeroArg();
  ok &= testIndirectTailCallInheritsReturnSlots();
  ok &= testNarrowParameterConnects();
  ok &= testPartialWriteThroughBitsUsePre();
  ok &= testCallOutSinksToSuccessorBlock();
  ok &= testPrologueReloadAfterClobberKeepsEntryParam();
  ok &= testUnknownExternalMultiCallsiteDoesNotInflate();
  ok &= testUnobservedExternalReturnStaysVoid();
  ok &= testKnownVarArgOpenDoesNotPassUntouchedEntry();
  ok &= testDuplicateCallsiteIdInSiblingBlocks();
  return ok ? 0 : 1;
}
