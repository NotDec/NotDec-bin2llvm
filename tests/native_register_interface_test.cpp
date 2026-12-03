#include "RegisterTestHarness.h"

#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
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

bool moduleHasInstructionMetadata(llvm::Module &module,
                                  llvm::StringRef name) {
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (inst.getMetadata(name) != nullptr) {
        return true;
      }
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


struct InternalVarArgInterfaceFixture {
  llvm::Function *Callee = nullptr;
  llvm::GlobalVariable *Rdi = nullptr;
  llvm::GlobalVariable *Rsi = nullptr;
  llvm::GlobalVariable *Rdx = nullptr;
  llvm::GlobalVariable *R8 = nullptr;
  llvm::GlobalVariable *R9 = nullptr;
  llvm::GlobalVariable *Rax = nullptr;
  std::vector<llvm::GlobalVariable *> Zmm;
  llvm::GlobalVariable *Sink = nullptr;
  llvm::GlobalVariable *Sink2 = nullptr;
};

// 带 va_start 的内部变参函数（固定 2 参 RDI/RSI）+ 调用者骨架。两个新路径
// 用例共用它，只在 caller 写入的实参和 AL 上不同。
InternalVarArgInterfaceFixture
buildInternalVarArgInterfaceFixture(llvm::Module &module,
                                    llvm::StringRef calleeName) {
  llvm::LLVMContext &context = module.getContext();
  attachTestIntegerAndFloatVarArgAbi(module);
  InternalVarArgInterfaceFixture fixture;
  fixture.Rdi = createRegisterGlobal(module, "RDI");
  fixture.Rsi = createRegisterGlobal(module, "RSI");
  fixture.Rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  fixture.R8 = createRegisterGlobal(module, "R8");
  fixture.R9 = createRegisterGlobal(module, "R9");
  fixture.Rax = createRegisterGlobal(module, "RAX");
  auto *zmmType = llvm::IntegerType::get(context, 512);
  for (unsigned index = 0; index < 8; ++index) {
    fixture.Zmm.push_back(createRegisterGlobal(
        module, "ZMM" + std::to_string(index), zmmType, 4608 + 64 * index,
        64));
  }
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  fixture.Sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      calleeName + "_sink");
  fixture.Sink2 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      calleeName + "_sink2");
  llvm::Function *consumer = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, calleeName + "_consumer", module);
  auto *calleeType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i64Type, i64Type}, true);
  fixture.Callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, calleeName, module);
  fixture.Callee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=2")}));
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", fixture.Callee);
  llvm::IRBuilder<> builder(entry);
  // 两个固定参数必须写到不同地址，否则同一 sink 的后一次 store 会把前一次
  // 判成死写，RDI 的入口读随之消失，测试就退化成“固定 1 参”。
  builder.CreateStore(loadRegister(builder, fixture.Rdi, "RDI", "fmt"),
                      fixture.Sink);
  builder.CreateStore(loadRegister(builder, fixture.Rsi, "RSI", "arg1"),
                      fixture.Sink2);
  llvm::AllocaInst *va = builder.CreateAlloca(i64Type, nullptr, "va");
  llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::vastart, {ptrType});
  builder.CreateCall(vaStart, {va});
  builder.CreateCall(consumer, {va});
  builder.CreateRetVoid();
  return fixture;
}

llvm::CallBase *findCallTo(llvm::Function &caller, llvm::StringRef calleeName) {
  for (llvm::Instruction &inst : llvm::instructions(caller)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == calleeName) {
      return call;
    }
  }
  return nullptr;
}

bool expectNoRegisterLoads(llvm::Function *function,
                           llvm::ArrayRef<llvm::StringRef> names,
                           const char *message) {
  if (function == nullptr) {
    return false;
  }
  bool ok = true;
  for (llvm::StringRef name : names) {
    ok &= expect(!hasRegisterLoad(*function, name), message);
  }
  return ok;
}

// 新路径（local-register-ssa + register-interface-rewrite）的内部 vararg：
// AL=0 时浮点尾巴必须为 0，不能把未触碰的 ZMM0..7 / R8/R9 全变成 call_in。
bool testInternalVarArgRespectsAlZeroAndSkipsUntouchedZmm() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-al-zero", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "internal_vararg_zero");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_internal_vararg_zero",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, llvm::ConstantInt::get(i64Type, 42),
                "RSI");
  storeRegister(builder, fixture.Rdx, llvm::ConstantInt::get(i64Type, 7),
                "RDX");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_internal_vararg_zero");
  llvm::Function *callee = module.getFunction("internal_vararg_zero");
  llvm::CallBase *call =
      caller != nullptr
          ? findCallTo(*caller, "internal_vararg_zero")
          : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "internal vararg AL=0 callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "AL=0 internal vararg did not keep its two fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "AL=0 internal vararg did not narrow to (i64, i64, i64)");
  if (call != nullptr && call->arg_size() == 3) {
    for (unsigned index = 0; index < 3; ++index) {
      ok &= expect(call->getArgOperand(index)->getType()->isIntegerTy(64),
                   "AL=0 internal vararg argument is not i64");
    }
  }
  ok &= expectNoRegisterLoads(
      caller, {"R8", "R9", "ZMM0", "ZMM1", "ZMM2", "ZMM3", "ZMM4", "ZMM5",
               "ZMM6", "ZMM7"},
      "AL=0 internal vararg left an untouched register read");
  return ok && verifyOk(module,
                        "module failed verifier after internal vararg AL=0 test");
}

// AL=1：同一内部 vararg 调用点只应带 1 个浮点尾巴（ZMM0 的低 64 位），
// 不能把 ZMM1..7 也塞成 double 实参。
bool testInternalVarArgPassesFloatWhenAlNonZero() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-al-one", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "internal_vararg_float");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_internal_vararg_float",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, llvm::ConstantInt::get(i64Type, 42),
                "RSI");
  llvm::StoreInst *zmmStore = storeRegister(
      builder, fixture.Zmm[0],
      llvm::ConstantInt::get(zmmType,
                             llvm::APInt(512, 0x3ff0000000000000ULL)),
      "ZMM0");
  zmmStore->setMetadata(
      "notdec.register.float_write",
      llvm::MDNode::get(context, llvm::MDString::get(context, "1")));
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 1),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_internal_vararg_float");
  llvm::Function *callee = module.getFunction("internal_vararg_float");
  llvm::CallBase *call =
      caller != nullptr
          ? findCallTo(*caller, "internal_vararg_float")
          : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "internal vararg AL=1 callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "AL=1 internal vararg did not keep its two fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "AL=1 internal vararg did not keep exactly one float tail");
  unsigned floatArgs = 0;
  if (call != nullptr) {
    for (llvm::Value *arg : call->args()) {
      if (arg->getType()->isFloatingPointTy()) {
        ++floatArgs;
      }
    }
    ok &= expect(floatArgs == 1,
                 "AL=1 internal vararg passed more than one float argument");
    ok &= expect(call->arg_size() == 3 &&
                     call->getArgOperand(2)->getType()->isDoubleTy(),
                 "AL=1 internal vararg float tail is not double");
  }
  ok &= expectNoRegisterLoads(
      caller, {"ZMM1", "ZMM2", "ZMM3", "ZMM4", "ZMM5", "ZMM6", "ZMM7"},
      "AL=1 internal vararg read more than the first ZMM tail");
  return ok && verifyOk(
                   module,
                   "module failed verifier after internal vararg AL=1 test");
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


// `(%ret + 4095) & -4096` 的页对齐：Add 必须把低 12 位进位也当成返回值的
// 被观察位，否则 callee 的 RAX 返回槽只剩高位，被中段返回槽规则丢弃，
// 调用点退回 RAX.clobber_read。
bool testAlignedReturnValueNotDroppedByAddCarry() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aligned-return-add-carry", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "aligned_sink");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "aligned_callee", module);
  llvm::IRBuilder<> calleeBuilder(
      llvm::BasicBlock::Create(context, "entry", callee));
  storeRegister(calleeBuilder, rax,
                llvm::ConstantInt::get(i64, 0x12345000), "RAX");
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "aligned_caller", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::CallInst *originalCall = callerBuilder.CreateCall(callee);
  llvm::Value *returned = loadRegister(callerBuilder, rax, "RAX", "returned");
  llvm::Value *sum = callerBuilder.CreateAdd(
      returned, llvm::ConstantInt::get(i64, 4095), "page.offset");
  llvm::Value *aligned = callerBuilder.CreateAnd(
      sum, llvm::ConstantInt::get(i64, -4096LL), "page.aligned");
  callerBuilder.CreateStore(aligned, sink);
  callerBuilder.CreateRetVoid();
  (void)originalCall;

  // 给 caller 一个调用者，避免顶层 ABI 返回槽把 callee 的 RAX 全宽标成
  // live-out；这样 LiveOut 只由页对齐的 Add 掩码驱动。
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "aligned_root", module);
  llvm::Function *rootTail = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "aligned_root_tail",
      module);
  llvm::IRBuilder<> rootBuilder(
      llvm::BasicBlock::Create(context, "entry", root));
  rootBuilder.CreateCall(caller);
  rootBuilder.CreateCall(rootTail);
  rootBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("aligned_callee");
  caller = module.getFunction("aligned_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "aligned return callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->getReturnType()->isIntegerTy(64),
               "aligned callee did not recover its i64 RAX return");
  const llvm::CallBase *typedCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        call != nullptr && call->getCalledFunction() == callee) {
      typedCall = call;
    }
    ok &= expect(!instructionTouchesRegister(inst, rax),
                 "aligned return kept an RAX register read/write");
  }
  ok &= expect(typedCall != nullptr, "aligned callee call disappeared");
  ok &= expect(typedCall != nullptr &&
                   typedCall->getFunctionType()->getReturnType()
                       ->isIntegerTy(64),
               "aligned call did not use the recovered i64 return");
  return ok &&
         verifyOk(module, "module failed verifier after aligned return carry");
}

// 调用者只观察返回值的高位（`and %ret, 0xFF00`）：只要 callee 的
// MayBeDefined 覆盖 bit 0，返回槽就不能被当成中段读丢弃，也不能退回 i64，
// 而应恢复成自然宽度 i16。
bool testHighBitReturnMaskKeepsReturnSlot() {
  llvm::LLVMContext context;
  llvm::Module module("interface-high-bit-return-mask", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "high_return_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "high_return_callee",
      module);
  llvm::IRBuilder<> calleeBuilder(
      llvm::BasicBlock::Create(context, "entry", callee));
  storeRegister(calleeBuilder, rax, llvm::ConstantInt::get(i64, 0xABCD),
                "RAX");
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "high_return_caller",
      module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  callerBuilder.CreateCall(callee);
  llvm::Value *returned =
      loadRegister(callerBuilder, rax, "RAX", "returned");
  llvm::Value *highBits = callerBuilder.CreateAnd(
      returned, llvm::ConstantInt::get(i64, 0xFF00), "return.bits8_15");
  callerBuilder.CreateStore(highBits, sink);
  callerBuilder.CreateRetVoid();

  // 同上：caller 不能是顶层 ABI 根，否则返回槽会被整宽 ABI live-out 撑满。
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "high_return_root",
      module);
  llvm::Function *rootTail = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "high_return_root_tail",
      module);
  llvm::IRBuilder<> rootBuilder(
      llvm::BasicBlock::Create(context, "entry", root));
  rootBuilder.CreateCall(caller);
  rootBuilder.CreateCall(rootTail);
  rootBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("high_return_callee");
  caller = module.getFunction("high_return_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "high return callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->getReturnType()->isIntegerTy(16),
               "high-bit return mask did not recover the natural i16 return");
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rax),
                 "high-bit return kept an RAX register read/write");
  }
  return ok &&
         verifyOk(module, "module failed verifier after high-bit return mask");
}

// 稀疏被观察位（`and %edx, 1` / `and %edx, 8` -> mask 0x09）不能把 RDX 形参
// 退回整寄存器 i64。调用点只写 32 位 EDX（x64 零扩展），形参必须 <= 32 位，
// 才能被 Phase 1 的 call_in 完整覆盖，不生成 RDX.arg.gap_read。
bool testSparseDemandedMaskDoesNotWidenToI64() {
  llvm::LLVMContext context;
  llvm::Module module("interface-sparse-demanded-mask", context);
  attachTestAbiWithInputs(module, {"RDX"});
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "sparse_branch_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rdx->getType(), i32, 64, 32);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdx->getType(), i32, 64, 32);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "sparse_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::BasicBlock *calleeTaken =
      llvm::BasicBlock::Create(context, "taken", callee);
  llvm::BasicBlock *calleeZero =
      llvm::BasicBlock::Create(context, "zero", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *entry = calleeBuilder.CreateCall(
      partialRead32, {rdx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "entry.edx");
  llvm::Value *bit0 = calleeBuilder.CreateAnd(entry, 1, "edx.bit0");
  llvm::Value *bit3 = calleeBuilder.CreateAnd(entry, 8, "edx.bit3");
  llvm::Value *test0 = calleeBuilder.CreateICmpNE(
      bit0, llvm::ConstantInt::get(i32, 0), "test.bit0");
  llvm::Value *test3 = calleeBuilder.CreateICmpNE(
      bit3, llvm::ConstantInt::get(i32, 0), "test.bit3");
  llvm::Value *condition = calleeBuilder.CreateOr(test0, test3, "sparse.any");
  calleeBuilder.CreateCondBr(condition, calleeTaken, calleeZero);
  llvm::IRBuilder<> takenBuilder(calleeTaken);
  takenBuilder.CreateStore(llvm::ConstantInt::get(i32, 1), sink);
  takenBuilder.CreateRetVoid();
  llvm::IRBuilder<> zeroBuilder(calleeZero);
  zeroBuilder.CreateStore(llvm::ConstantInt::get(i32, 0), sink);
  zeroBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "sparse_caller", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  // x86-64 写 EDX 会零扩展清掉 RDX 高 32 位；这里只发 32 位 call_in 证据。
  callerBuilder.CreateCall(partialWrite32,
                          {rdx, llvm::ConstantInt::get(i32, 9),
                           llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("sparse_callee");
  caller = module.getFunction("sparse_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "sparse demand callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->arg_size() == 1,
               "sparse RDX entry did not become exactly one parameter");
  if (callee->arg_size() == 1) {
    llvm::Type *type = callee->getArg(0)->getType();
    ok &= expect(type->isIntegerTy() && type->getIntegerBitWidth() <= 32,
                 "sparse RDX parameter widened beyond i32 (likely i64)");
  }
  ok &= expect(!hasRegisterLoad(*callee, "RDX"),
               "sparse RDX parameter degraded to a register read");
  ok &= expect(!hasRegisterLoad(*caller, "RDX"),
               "sparse callsite degraded to an RDX register read");
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> partial =
            notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
      ok &= expect(partial->Global != rdx,
                   "sparse callsite emitted RDX.arg.gap_read");
    }
    ok &= expect(!call->getName().contains("RDX.arg.gap_read"),
                 "sparse callsite emitted a named RDX.arg.gap_read");
  }
  return ok &&
         verifyOk(module, "module failed verifier after sparse demanded mask");
}

// `and %rdi, 0x600` 的位级 EntryDemanded 只有 bits 9..10，但原始结构效应
// MayUseEntryMask 含 bit 0，它仍是真正的 RDI 参数，应恢复成自然宽度 i16；
// 而"先写 AL 再读 EAX"的原始入口读从 bit 8 开始，默认模式必须继续拒绝形参。
bool testHighBitMaskTestKeepsEntryParameter() {
  llvm::LLVMContext context;
  llvm::Module module("interface-high-bit-mask-entry-param", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mid_entry_sink");
  auto *highSink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "high_mask_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *highCallee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "high_mask_callee", module);
  llvm::BasicBlock *highEntry =
      llvm::BasicBlock::Create(context, "entry", highCallee);
  llvm::BasicBlock *highTaken =
      llvm::BasicBlock::Create(context, "taken", highCallee);
  llvm::BasicBlock *highZero =
      llvm::BasicBlock::Create(context, "zero", highCallee);
  llvm::IRBuilder<> highBuilder(highEntry);
  llvm::Value *incoming = loadRegister(highBuilder, rdi, "RDI", "entry.rdi");
  llvm::Value *masked = highBuilder.CreateAnd(
      incoming, llvm::ConstantInt::get(i64, 0x600), "rdi.bits9_10");
  llvm::Value *test = highBuilder.CreateICmpNE(
      masked, llvm::ConstantInt::get(i64, 0), "rdi.mask.nonzero");
  highBuilder.CreateCondBr(test, highTaken, highZero);
  llvm::IRBuilder<> highTakenBuilder(highTaken);
  highTakenBuilder.CreateStore(llvm::ConstantInt::get(i32, 1), highSink);
  highTakenBuilder.CreateRetVoid();
  llvm::IRBuilder<> highZeroBuilder(highZero);
  highZeroBuilder.CreateStore(llvm::ConstantInt::get(i32, 0), highSink);
  highZeroBuilder.CreateRetVoid();

  llvm::Function *midCallee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mid_entry_callee", module);
  llvm::IRBuilder<> midBuilder(
      llvm::BasicBlock::Create(context, "entry", midCallee));
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdi->getType(), i8, 64, 8);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rdi->getType(), i32, 64, 32);
  midBuilder.CreateCall(partialWrite,
                        {rdi, llvm::ConstantInt::get(i8, 7),
                         llvm::ConstantInt::get(i64, 0)});
  llvm::Value *midValue = midBuilder.CreateCall(
      partialRead, {rdi, llvm::ConstantInt::get(i64, 0)}, "entry.eax");
  midBuilder.CreateStore(midValue, sink);
  midBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  highCallee = module.getFunction("high_mask_callee");
  midCallee = module.getFunction("mid_entry_callee");
  ok &= expect(highCallee != nullptr && midCallee != nullptr,
               "high/mid mask callee is missing");
  if (highCallee == nullptr || midCallee == nullptr) {
    return false;
  }
  ok &= expect(highCallee->arg_size() == 1,
               "high-bit mask dropped the real RDI parameter");
  if (highCallee->arg_size() == 1) {
    llvm::Argument *arg = highCallee->getArg(0);
    ok &= expect(arg->getName() == "RDI.arg",
                 "high-bit mask parameter has the wrong name");
    ok &= expect(arg->getType()->isIntegerTy(16),
                 "high-bit mask parameter is not the natural-width i16");
  }
  ok &= expect(!hasRegisterLoad(*highCallee, "RDI"),
               "high-bit mask left an RDI.entry.gap_read");
  bool midHasRdiArg = false;
  for (const llvm::Argument &arg : midCallee->args()) {
    midHasRdiArg |= arg.getName().starts_with("RDI");
  }
  ok &= expect(!midHasRdiArg,
               "true mid-register read created an RDI parameter in default mode");
  return ok &&
         verifyOk(module, "module failed verifier after high-bit mask test");
}

// 未知外部 @custom_ext 由 @setup_ext 的两个显式 store（以及 @wrap_ext 本地
// 物化的第三个实参）推出固定 2 参 + 尾巴。@wrap_ext 自己不读写 RDI/RSI，
// 只把入口值透传给 @custom_ext。刷新后的 summary 必须把这两个入口值记成
// MayUseEntry，给 @wrap_ext 恢复两个形参，并让 @call_wrap 的调用点直接传
// (10, 20) 而不是回退成寄存器 store。
bool testPassthroughToInferredUnknownExternalKeepsEntryParam() {
  llvm::LLVMContext context;
  llvm::Module module("interface-passthrough-unknown-external", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "custom_ext", module);

  llvm::Function *setup = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "setup_ext", module);
  llvm::IRBuilder<> setupBuilder(
      llvm::BasicBlock::Create(context, "entry", setup));
  storeRegister(setupBuilder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
  storeRegister(setupBuilder, rsi, llvm::ConstantInt::get(i64Type, 2), "RSI");
  setupBuilder.CreateCall(external);
  setupBuilder.CreateRetVoid();

  llvm::Function *wrapper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "wrap_ext", module);
  llvm::IRBuilder<> wrapperBuilder(
      llvm::BasicBlock::Create(context, "entry", wrapper));
  // 第三个实参是本地值（对应 FUN_4acf0 调用 qvfprintf 前 `mov %rsp,%rdx`），
  // 它让形状推断看到 3 个实参证据，而 RDI/RSI 仍然只是入口透传。
  storeRegister(wrapperBuilder, rdx, llvm::ConstantInt::get(i64Type, 0),
                "RDX");
  wrapperBuilder.CreateCall(external);
  wrapperBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_wrap", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  storeRegister(callerBuilder, rdi, llvm::ConstantInt::get(i64Type, 10),
                "RDI");
  storeRegister(callerBuilder, rsi, llvm::ConstantInt::get(i64Type, 20),
                "RSI");
  callerBuilder.CreateCall(wrapper);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  wrapper = module.getFunction("wrap_ext");
  caller = module.getFunction("call_wrap");
  ok &= expect(wrapper != nullptr && caller != nullptr,
               "passthrough external wrapper/caller is missing");
  if (wrapper == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(wrapper->arg_size() == 2,
               "wrap_ext did not recover both passthrough parameters");
  ok &= expect(wrapper->getFunctionType()->getNumParams() == 2,
               "wrap_ext type has the wrong fixed parameter count");
  if (wrapper->arg_size() == 2) {
    ok &= expect(wrapper->getArg(0)->getType()->isIntegerTy(64) &&
                     wrapper->getArg(1)->getType()->isIntegerTy(64),
                 "wrap_ext passthrough parameters are not i64");
    ok &= expect(wrapper->getArg(0)->getName() == "RDI.arg" &&
                     wrapper->getArg(1)->getName() == "RSI.arg",
                 "wrap_ext passthrough parameter names are wrong");
  }
  ok &= expect(!hasRegisterLoad(*wrapper, "RDI"),
               "wrap_ext kept an RDI register read");
  ok &= expect(!hasRegisterLoad(*wrapper, "RSI"),
               "wrap_ext kept an RSI register read");
  llvm::CallBase *call = findCallTo(*caller, "wrap_ext");
  ok &= expect(call != nullptr, "call_wrap does not call wrap_ext");
  if (call != nullptr) {
    ok &= expect(call->arg_size() == 2,
                 "call_wrap did not pass both recovered arguments");
    if (call->arg_size() == 2) {
      auto *arg0 = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      auto *arg1 = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
      ok &= expect(arg0 != nullptr && arg0->getZExtValue() == 10,
                   "call_wrap first argument is not 10");
      ok &= expect(arg1 != nullptr && arg1->getZExtValue() == 20,
                   "call_wrap second argument is not 20");
    }
  }
  ok &= expect(!hasRegisterStore(*caller, "RDI"),
               "call_wrap kept a store to RDI");
  ok &= expect(!hasRegisterStore(*caller, "RSI"),
               "call_wrap kept a store to RSI");
  return ok &&
         verifyOk(module, "module failed verifier after external passthrough test");
}

// FUN_4acf0 形态：内部 vararg 函数（含 va_start）不显式读写入口 RDI/RSI，而是
// 把它们直接透传给未知外部 @custom_vfprintf；@setup_vfprintf 用三个显式 store
// 把 @custom_vfprintf 推成 (i64, i64, i64)。内部函数里的 RDX 是本地常量，所以
// 真正来自入口的固定参数只有 RDI/RSI。刷新 summary 后它必须恢复成
// (i64, i64, ...)，调用者按实参调用且不留下寄存器 store / partial_write。
bool testVarArgPassthroughToInferredUnknownExternal() {
  llvm::LLVMContext context;
  llvm::Module module("interface-vararg-passthrough-unknown-external", context);
  attachTestIntegerAndFloatVarArgAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "custom_vfprintf", module);

  llvm::Function *setup = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "setup_vfprintf", module);
  llvm::IRBuilder<> setupBuilder(
      llvm::BasicBlock::Create(context, "entry", setup));
  storeRegister(setupBuilder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
  storeRegister(setupBuilder, rsi, llvm::ConstantInt::get(i64Type, 2), "RSI");
  storeRegister(setupBuilder, rdx, llvm::ConstantInt::get(i64Type, 3), "RDX");
  setupBuilder.CreateCall(external);
  setupBuilder.CreateRetVoid();

  llvm::Function *internal = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {i64Type, i64Type}, /*isVarArg=*/true),
      llvm::GlobalValue::InternalLinkage, "internal_vfprintf", module);
  internal->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=2")}));
  llvm::IRBuilder<> internalBuilder(
      llvm::BasicBlock::Create(context, "entry", internal));
  llvm::AllocaInst *va = internalBuilder.CreateAlloca(i64Type, nullptr, "va");
  llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::vastart, {ptrType});
  internalBuilder.CreateCall(vaStart, {va});
  // 第三个外部实参是本地常量，不是入口值：只有 RDI/RSI 是真正透传的固定参数。
  storeRegister(internalBuilder, rdx, llvm::ConstantInt::get(i64Type, 0),
                "RDX");
  internalBuilder.CreateCall(external);
  internalBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_internal_vfprintf",
      module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  storeRegister(callerBuilder, rdi, llvm::ConstantInt::get(i64Type, 10),
                "RDI");
  storeRegister(callerBuilder, rsi, llvm::ConstantInt::get(i64Type, 20),
                "RSI");
  storeRegister(callerBuilder, rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  callerBuilder.CreateCall(internal,
                           {llvm::ConstantInt::get(i64Type, 0),
                            llvm::ConstantInt::get(i64Type, 0)});
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  internal = module.getFunction("internal_vfprintf");
  caller = module.getFunction("call_internal_vfprintf");
  ok &= expect(internal != nullptr && caller != nullptr,
               "vararg passthrough callee/caller is missing");
  if (internal == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(internal->isVarArg(),
               "internal_vfprintf lost its vararg signature");
  ok &= expect(internal->getFunctionType()->getNumParams() == 2,
               "internal_vfprintf did not recover two fixed parameters");
  if (internal->getFunctionType()->getNumParams() == 2) {
    ok &= expect(internal->getArg(0)->getType()->isIntegerTy(64) &&
                     internal->getArg(1)->getType()->isIntegerTy(64),
                 "internal_vfprintf fixed parameters are not i64");
    ok &= expect(internal->getArg(0)->getName() == "RDI.arg" &&
                     internal->getArg(1)->getName() == "RSI.arg",
                 "internal_vfprintf fixed parameter names are wrong");
  }
  ok &= expect(!hasRegisterLoad(*internal, "RDI"),
               "internal_vfprintf kept an RDI register read");
  ok &= expect(!hasRegisterLoad(*internal, "RSI"),
               "internal_vfprintf kept an RSI register read");
  llvm::CallBase *call = findCallTo(*caller, "internal_vfprintf");
  ok &= expect(call != nullptr,
               "call_internal_vfprintf does not call internal_vfprintf");
  if (call != nullptr) {
    ok &= expect(call->arg_size() == 2,
                 "call_internal_vfprintf did not pass both fixed arguments");
    if (call->arg_size() == 2) {
      auto *arg0 = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      auto *arg1 = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
      ok &= expect(arg0 != nullptr && arg0->getZExtValue() == 10,
                   "call_internal_vfprintf first argument is not 10");
      ok &= expect(arg1 != nullptr && arg1->getZExtValue() == 20,
                   "call_internal_vfprintf second argument is not 20");
    }
  }
  ok &= expect(!hasRegisterStore(*caller, "RDI"),
               "call_internal_vfprintf kept a store to RDI");
  ok &= expect(!hasRegisterStore(*caller, "RSI"),
               "call_internal_vfprintf kept a store to RSI");
  ok &= expect(!hasPartialWriteCall(*caller),
               "call_internal_vfprintf kept a partial_write");
  ok &= expect(!hasPartialWriteCall(*internal),
               "internal_vfprintf kept a partial_write");
  return ok && verifyOk(
                   module,
                   "module failed verifier after vararg external passthrough test");
}

// `_ZdlPv` 是标准 void 外部原型：即使调用点观察了 RAX（存在 call_out），
// 也不能把它推断成返回 i64；声明必须保持 void(i64)，调用点保持 void。
bool testKnownVoidExternalDeleteStaysVoid() {
  llvm::LLVMContext context;
  llvm::Module module("interface-known-void-delete", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "delete_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "_ZdlPv", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_delete", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x1000),
                "RDI");
  builder.CreateCall(external);
  builder.CreateStore(loadRegister(builder, rax, "RAX", "delete.ret"), sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  external = module.getFunction("_ZdlPv");
  caller = module.getFunction("call_delete");
  ok &= expect(external != nullptr, "known void _ZdlPv declaration is missing");
  ok &= expect(caller != nullptr, "caller of _ZdlPv is missing");
  if (external != nullptr) {
    ok &= expect(external->getReturnType()->isVoidTy(),
                 "_ZdlPv was inferred to return i64");
    ok &= expect(external->getFunctionType()->getNumParams() == 1,
                 "_ZdlPv did not keep its size argument");
    if (external->getFunctionType()->getNumParams() == 1) {
      ok &= expect(external->getArg(0)->getType()->isIntegerTy(64),
                   "_ZdlPv size argument is not i64");
    }
  }
  if (caller != nullptr) {
    llvm::CallBase *call = findCallTo(*caller, "_ZdlPv");
    ok &= expect(call != nullptr, "call_delete does not call _ZdlPv");
    if (call != nullptr) {
      ok &= expect(call->getType()->isVoidTy(),
                   "_ZdlPv call site was given a return value");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after void delete test");
}

// libgcc __udivti3：4 个 i64 实参，128 位结果由 {RAX, RDX} 返回。调用后
// 同时读 RAX/RDX 必须变成 { i64, i64 } 返回的两个分量，不能把 RDX 落成
// clobber_read。
bool testUdivti3ReturnsRaxAndRdxPair() {
  llvm::LLVMContext context;
  llvm::Module module("interface-udivti3-pair", context);
  attachTestIntegerAndFloatVarArgAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *hiSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "udiv_hi_sink");
  auto *loSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "udiv_lo_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__udivti3", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_udivti3", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 100), "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 0), "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(i64Type, 1), "RDX");
  storeRegister(builder, rcx, llvm::ConstantInt::get(i64Type, 0), "RCX");
  builder.CreateCall(external);
  builder.CreateStore(loadRegister(builder, rax, "RAX", "udiv.hi"), hiSink);
  builder.CreateStore(loadRegister(builder, rdx, "RDX", "udiv.lo"), loSink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  external = module.getFunction("__udivti3");
  caller = module.getFunction("call_udivti3");
  ok &= expect(external != nullptr, "__udivti3 declaration is missing");
  ok &= expect(caller != nullptr, "caller of __udivti3 is missing");
  if (external != nullptr) {
    llvm::FunctionType *type = external->getFunctionType();
    ok &= expect(type->getNumParams() == 4,
                 "__udivti3 did not get four 64-bit arguments");
    for (unsigned index = 0; index < type->getNumParams(); ++index) {
      ok &= expect(type->getParamType(index)->isIntegerTy(64),
                   "__udivti3 argument is not i64");
    }
    ok &= expect(external->getReturnType()->isStructTy(),
                 "__udivti3 return is not an RAX/RDX pair");
    if (auto *structType =
            llvm::dyn_cast<llvm::StructType>(external->getReturnType())) {
      ok &= expect(structType->getNumElements() == 2,
                   "__udivti3 return does not have two registers");
      for (unsigned index = 0; index < structType->getNumElements(); ++index) {
        ok &= expect(structType->getElementType(index)->isIntegerTy(64),
                     "__udivti3 return element is not i64");
      }
    }
  }
  if (caller != nullptr) {
    ok &= expect(!hasRegisterLoad(*caller, "RDX"),
                 "__udivti3 left an RDX clobber read");
    llvm::CallBase *call = findCallTo(*caller, "__udivti3");
    ok &= expect(call != nullptr, "call_udivti3 does not call __udivti3");
    if (call != nullptr && external != nullptr) {
      ok &= expect(call->getType() == external->getReturnType(),
                   "__udivti3 call site type does not match its declaration");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after __udivti3 pair test");
}

// (a) 帧上只有地址比较（icmp）时不能把整帧判成逃逸：死 RBX 保存仍要删。
// (b) 帧低偏移经 ptrtoint 逃逸给调用后，未取址槽上已证保留 RBX 的死保存
// 可以删，但逃逸低偏移上的普通 store 必须保留。
bool testEraseDeadCalleeSavedStoreOnEscapedAndICmpFrame() {
  llvm::LLVMContext context;
  llvm::Module module("interface-frame-save-cleanup", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *cmpSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_cmp_sink");
  auto *opaqueSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_opaque_slot");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "frame_escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  // (a) 帧只被 icmp 比较（结果仍然活跃，避免被 InstCombine 提前删掉），
  // 槽里的 RBX 保存没有任何读者。
  llvm::Function *icmpOnly = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "icmp_only_frame", module);
  llvm::BasicBlock *icmpEntry =
      llvm::BasicBlock::Create(context, "entry", icmpOnly);
  llvm::IRBuilder<> ib(icmpEntry);
  auto *icmpFrameType = llvm::ArrayType::get(i8Type, 32);
  llvm::AllocaInst *icmpFrame =
      ib.CreateAlloca(icmpFrameType, nullptr, "notdec_stack.native");
  ib.CreateCall(keep, {icmpFrame});
  llvm::Value *icmpRbxSlot = ib.CreateInBoundsGEP(
      i8Type, icmpFrame,
      llvm::ConstantInt::get(i64Type, 8), "rbx.slot");
  ib.CreateStore(loadRegister(ib, rbx, "RBX", "entry.rbx"), icmpRbxSlot);
  llvm::Value *opaque = ib.CreateLoad(ptrType, opaqueSlot, "opaque");
  llvm::Value *cmp = ib.CreateICmpEQ(icmpFrame, opaque, "frame.cmp");
  llvm::Value *selected =
      ib.CreateSelect(cmp, llvm::ConstantInt::get(i64Type, 7),
                      llvm::ConstantInt::get(i64Type, 9), "frame.sel");
  ib.CreateStore(selected, cmpSink);
  ib.CreateRetVoid();

  // (b) 低偏移 16 被 ptrtoint 取址并逃逸；RBX 保存在 40，无任何读者。
  llvm::Function *escaped = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "escaped_frame", module);
  llvm::BasicBlock *escapedEntry =
      llvm::BasicBlock::Create(context, "entry", escaped);
  llvm::IRBuilder<> eb(escapedEntry);
  auto *escapedFrameType = llvm::ArrayType::get(i8Type, 64);
  llvm::AllocaInst *escapedFrame =
      eb.CreateAlloca(escapedFrameType, nullptr, "notdec_stack.native");
  eb.CreateCall(keep, {escapedFrame});
  llvm::Value *lowSlot = eb.CreateInBoundsGEP(
      i8Type, escapedFrame, llvm::ConstantInt::get(i64Type, 16), "low.slot");
  eb.CreateStore(llvm::ConstantInt::get(i64Type, 0x1234), lowSlot);
  llvm::Value *rbxSlot = eb.CreateInBoundsGEP(
      i8Type, escapedFrame, llvm::ConstantInt::get(i64Type, 40), "rbx.slot");
  eb.CreateStore(loadRegister(eb, rbx, "RBX", "entry.rbx"), rbxSlot);
  llvm::Value *lowAddress = eb.CreatePtrToInt(lowSlot, i64Type, "low.addr");
  eb.CreateCall(escapeSink, {lowAddress});
  eb.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  icmpOnly = module.getFunction("icmp_only_frame");
  escaped = module.getFunction("escaped_frame");
  ok &= expect(icmpOnly != nullptr && escaped != nullptr,
               "frame-save cleanup functions are missing");
  if (icmpOnly != nullptr) {
    ok &= expect(!hasRegisterLoad(*icmpOnly, "RBX"),
                 "dead RBX save survived the icmp-only frame");
    ok &= expect(!hasRegisterStore(*icmpOnly, "RBX"),
                 "dead RBX save kept an RBX register write");
  }
  if (escaped != nullptr) {
    ok &= expect(!hasRegisterLoad(*escaped, "RBX"),
                 "dead RBX save on an escaped frame kept its entry read");
    bool lowStoreFound = false;
    for (const llvm::Instruction &inst : llvm::instructions(*escaped)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      const auto *value =
          llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
      if (value != nullptr && value->getZExtValue() == 0x1234) {
        lowStoreFound = true;
      }
    }
    ok &= expect(lowStoreFound,
                 "ordinary store at the escaped low slot was deleted");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after frame-save cleanup test");
}

// 跨槽多跳 re-save + 逃逸低偏移缓冲区：entry RBX -> slotA -> load/phi ->
// slotB 必须整条链删掉；同帧低偏移的普通 store 即使帧已逃逸也必须保留。
bool testEraseMultiHopAndColdBlockPreservedCalleeSavedSaves() {
  llvm::LLVMContext context;
  llvm::Module module("interface-multi-hop-frame-save", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *lowSink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_hop_low_sink");
  auto *branchCondition = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_hop_branch_condition");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "multi_hop_resave", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slotA = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "slot.a");
  builder.CreateStore(loadRegister(builder, rbx, "RBX", "rbx.entry"), slotA);
  llvm::Value *lowSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "low.slot");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x1234), lowSlot);
  builder.CreateBr(loop);

  builder.SetInsertPoint(loop);
  llvm::PHINode *index =
      builder.CreatePHI(i64Type, 2, "low.index");
  index->addIncoming(llvm::ConstantInt::get(i64Type, 0), entry);
  llvm::Value *lowPointer =
      builder.CreateGEP(i8Type, frame, index, "low.index.ptr");
  builder.CreateStore(builder.CreateLoad(i8Type, lowPointer, "low.value"),
                      lowSink);
  llvm::Value *next =
      builder.CreateAdd(index, llvm::ConstantInt::get(i64Type, 1), "next");
  index->addIncoming(next, loop);
  builder.CreateCondBr(
      builder.CreateICmpEQ(next, llvm::ConstantInt::get(i64Type, 8), "done"),
      exit, loop);

  builder.SetInsertPoint(exit);
  builder.CreateCondBr(
      builder.CreateICmpNE(
          builder.CreateLoad(i64Type, branchCondition, "branch.cond"),
          llvm::ConstantInt::get(i64Type, 0), "take.left"),
      left, right);

  builder.SetInsertPoint(left);
  llvm::Value *leftValue =
      builder.CreateLoad(i64Type, slotA, "slot.a.left");
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  llvm::Value *rightValue =
      builder.CreateLoad(i64Type, slotA, "slot.a.right");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *reloaded = builder.CreatePHI(i64Type, 2, "slot.a.phi");
  reloaded->addIncoming(leftValue, left);
  reloaded->addIncoming(rightValue, right);
  llvm::Value *slotB = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 40), "slot.b");
  builder.CreateStore(reloaded, slotB);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("multi_hop_resave");
  bool ok = expect(function != nullptr, "multi-hop resave function is missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(!hasRegisterLoad(*function, "RBX"),
               "multi-hop RBX save chain kept an entry read");
  ok &= expect(!hasRegisterStore(*function, "RBX"),
               "multi-hop RBX save chain kept a register write");
  bool lowStoreFound = false;
  for (const llvm::Instruction &inst : llvm::instructions(*function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    const auto *value =
        store == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (value != nullptr && value->getZExtValue() == 0x1234) {
      lowStoreFound = true;
    }
  }
  ok &= expect(lowStoreFound,
               "ordinary store in the escaped low frame buffer was deleted");
  return ok &&
         verifyOk(module, "module failed verifier after multi-hop frame test");
}

// 内部变参调用的尾巴过滤：非变参、仅 1 个形参的调用者不能把未触碰的
// RSI/RDX 入口值当 ... 实参；真正的变参 wrapper 仍应把这些入口寄存器
// 原样转下去。
bool testInternalVarArgCallSkipsNonParamCallerEntryRegisters() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-caller-filter", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "internal_single_vararg_sink");
  auto *consumer = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "internal_single_vararg_consumer",
      module);
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, "internal_single_vararg", module);
  callee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=1")}));
  {
    llvm::IRBuilder<> cb(llvm::BasicBlock::Create(context, "entry", callee));
    cb.CreateStore(loadRegister(cb, rdi, "RDI", "fmt"), sink);
    llvm::AllocaInst *va = cb.CreateAlloca(i64Type, nullptr, "va");
    llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::vastart, {ptrType});
    cb.CreateCall(vaStart, {va});
    cb.CreateCall(consumer, {va});
    cb.CreateRetVoid();
  }

  llvm::Function *plain = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "plain_single_vararg_caller", module);
  {
    llvm::IRBuilder<> pb(llvm::BasicBlock::Create(context, "entry", plain));
    pb.CreateCall(callee,
                  {loadRegister(pb, rdi, "RDI", "plain.rdi.arg")});
    pb.CreateRetVoid();
  }
  llvm::Function *wrapper = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, true),
      llvm::GlobalValue::InternalLinkage, "vararg_wrapper_caller", module);
  wrapper->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=1")}));
  {
    llvm::IRBuilder<> wb(llvm::BasicBlock::Create(context, "entry", wrapper));
    wb.CreateCall(callee,
                  {loadRegister(wb, rdi, "RDI", "wrapper.rdi.arg")});
    wb.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  auto clearCallIns = [](llvm::CallBase &call) {
    uint64_t id = notdec::bin2llvm::getNativeRegisterCallsiteId(call);
    std::vector<llvm::CallInst *> nodes;
    for (llvm::Instruction &inst :
         llvm::instructions(*call.getFunction())) {
      auto *boundary = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (boundary == nullptr || boundary == &call) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*boundary);
      if (info && info->Kind ==
                      notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
          info->CallsiteId == id) {
        nodes.push_back(boundary);
      }
    }
    for (llvm::CallInst *node : nodes) {
      node->eraseFromParent();
    }
  };
  auto addBoundary = [&](llvm::IRBuilder<> &builder,
                         notdec::bin2llvm::NativeRegisterBoundaryKind kind,
                         llvm::GlobalVariable *global, llvm::Value *value,
                         uint64_t id, llvm::StringRef name) {
    return notdec::bin2llvm::createNativeRegisterBoundary(
        builder, kind, global, i64Type, 64, 0, value, name, id);
  };

  for (llvm::Function *caller : {plain, wrapper}) {
    llvm::CallBase *call = findCallTo(*caller, "internal_single_vararg");
    if (call == nullptr) {
      continue;
    }
    clearCallIns(*call);
    uint64_t id = notdec::bin2llvm::getNativeRegisterCallsiteId(*call);
    llvm::IRBuilder<> entryBuilder(
        &*caller->getEntryBlock().getFirstInsertionPt());
    llvm::Value *entryRdi = addBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        nullptr, 0, "entry.rdi");
    llvm::Value *entryRsi = addBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        nullptr, 0, "entry.rsi");
    llvm::Value *entryRdx = addBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        nullptr, 0, "entry.rdx");
    llvm::IRBuilder<> callBuilder(call);
    addBoundary(callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
                rdi, entryRdi, id, "call_in.rdi");
    addBoundary(callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
                rsi, entryRsi, id, "call_in.rsi");
    addBoundary(callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
                rdx, entryRdx, id, "call_in.rdx");
  }

  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  plain = module.getFunction("plain_single_vararg_caller");
  wrapper = module.getFunction("vararg_wrapper_caller");
  bool ok = expect(plain != nullptr && wrapper != nullptr,
                   "internal vararg caller filter functions are missing");
  if (plain != nullptr) {
    llvm::CallBase *call = findCallTo(*plain, "internal_single_vararg");
    ok &= expect(call != nullptr, "plain caller lost its internal vararg call");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "plain caller grew RSI/RDX vararg tails from untouched entries");
    ok &= expect(!hasRegisterLoad(*plain, "RSI") &&
                     !hasRegisterLoad(*plain, "RDX"),
                 "plain caller left untouched RSI/RDX entry reads");
  }
  if (wrapper != nullptr) {
    llvm::CallBase *call = findCallTo(*wrapper, "internal_single_vararg");
    ok &= expect(call != nullptr, "vararg wrapper lost its internal vararg call");
    ok &= expect(call != nullptr && call->arg_size() == 3,
                 "vararg wrapper did not forward its RSI/RDX register tail");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after internal vararg filter test");
}

// 标准 libstdc++ 红黑树重平衡入口是 4 参 void，不能被调用点观察出的 RAX
// 用法推成有返回值。
bool testStdlibRbTreeInsertAndRebalanceIsVoid() {
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  auto insert = prototypes.find(
      "_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_");
  auto increment = prototypes.find(
      "_ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base");
  return expect(insert != prototypes.end(),
                "libstdc++ Rb_tree insert prototype is missing") &&
         expect(insert != prototypes.end() && insert->second.FixedArgs == 4,
                "Rb_tree insert prototype does not take four arguments") &&
         expect(insert != prototypes.end() &&
                    insert->second.MaxReturnRegisters == 0 &&
                    !insert->second.TypedReturn.has_value(),
                "Rb_tree insert prototype is not void") &&
         expect(increment != prototypes.end() &&
                    increment->second.FixedArgs == 1 &&
                    increment->second.TypedReturn ==
                        notdec::bin2llvm::NativeExternalPrototype::ValueType::
                            PointerSized,
                "Rb_tree increment prototype is not a one-argument pointer "
                "return");
}

unsigned countLoadsOfGlobal(llvm::Module &module,
                            llvm::GlobalVariable *global) {
  unsigned count = 0;
  for (llvm::Function &function : module) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load != nullptr &&
          load->getPointerOperand()->stripPointerCasts() == global) {
        ++count;
      }
    }
  }
  return count;
}

const llvm::StoreInst *findStoreToGlobal(const llvm::Function &function,
                                         llvm::GlobalVariable *global) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == global) {
      return store;
    }
  }
  return nullptr;
}

// 调用点 SP 不落在 notdec_stack.native+0 的场景：caller 先 sub rsp，使
// 当前 SP = native frame + 16，第 7 个栈实参写在该槽。Phase 1 必须在
// 删除 @RSP 写之前把 +16 固化到调用点；否则 Phase 3 会去 frame+0 找实参
// 失败并把 callee 的栈形参裁掉。
bool testCallsiteSpOffsetPreservesNonZeroFrameStackArg() {
  llvm::LLVMContext context;
  llvm::Module module("interface-callsite-sp-offset", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "callsite_sp_offset_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const uint64_t wanted = 0x1122334455667788ULL;

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "callsite_sp_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *calleeAddress = calleeBuilder.CreateAdd(
      calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.address");
  llvm::Value *calleePointer =
      calleeBuilder.CreateIntToPtr(calleeAddress, ptrType);
  llvm::Value *calleeArg =
      calleeBuilder.CreateLoad(i64Type, calleePointer, "stack.arg.load");
  calleeBuilder.CreateStore(calleeArg, sink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "callsite_sp_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::AllocaInst *frame = callerBuilder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  callerBuilder.CreateCall(keep, {frame});
  llvm::Value *callerRsp =
      loadRegister(callerBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *adjustedRsp = callerBuilder.CreateSub(
      callerRsp, llvm::ConstantInt::get(i64Type, 16), "RSP.adjust");
  storeRegister(callerBuilder, rsp, adjustedRsp, "RSP");
  llvm::Value *outgoing = callerBuilder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "outgoing.slot");
  callerBuilder.CreateStore(llvm::ConstantInt::get(i64Type, wanted), outgoing);
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "callsite SP offset test left boundary nodes");
  callee = module.getFunction("callsite_sp_callee");
  caller = module.getFunction("callsite_sp_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "callsite SP offset functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1,
                 "non-zero SP offset stack argument was not recovered");
    if (callee->arg_size() == 1) {
      ok &= expect(callee->getArg(0)->getType()->isIntegerTy(64),
                   "recovered stack argument is not i64");
      ok &= expect(callee->getArg(0)->getName() == "stack+8.arg",
                   "recovered stack argument has the wrong name");
    }
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*callee, sink);
    ok &= expect(sinkStore != nullptr &&
                     sinkStore->getValueOperand() == callee->getArg(0),
                 "callee did not read the incoming stack argument");
  }
  if (caller != nullptr) {
    const llvm::CallBase *call = findCallTo(*caller, "callsite_sp_callee");
    const auto *argument =
        call == nullptr || call->arg_size() != 1
            ? nullptr
            : llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    ok &= expect(argument != nullptr && argument->getZExtValue() == wanted,
                 "caller did not pass the non-zero-offset frame argument");
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "callsite SP offset test kept a %RSP.entry load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after callsite SP offset test");
}

// callee 以 i8 和 i32 两次读 [RSP_entry+8]；同偏移必须合并成一个最宽
// i32 形参，窄读从该形参 trunc 提取，而不是 bolting 出两个重叠形参。
bool testOverlappingStackParamLoadsMergeToWidestSlot() {
  llvm::LLVMContext context;
  llvm::Module module("interface-overlap-stack-params", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *wideSink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "merge_wide_sink");
  auto *narrowSink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "merge_narrow_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "overlap_stack_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *calleeAddress = calleeBuilder.CreateAdd(
      calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.address");
  llvm::Value *calleePointer =
      calleeBuilder.CreateIntToPtr(calleeAddress, ptrType);
  llvm::Value *wide =
      calleeBuilder.CreateLoad(i32Type, calleePointer, "stack.arg.wide");
  calleeBuilder.CreateStore(wide, wideSink);
  llvm::Value *narrow =
      calleeBuilder.CreateLoad(i8Type, calleePointer, "stack.arg.narrow");
  calleeBuilder.CreateStore(narrow, narrowSink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "overlap_stack_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::AllocaInst *frame = callerBuilder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 16), nullptr, "notdec_stack.native");
  callerBuilder.CreateCall(keep, {frame});
  llvm::Value *callerRsp =
      loadRegister(callerBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *adjustedRsp = callerBuilder.CreateSub(
      callerRsp, llvm::ConstantInt::get(i64Type, 8), "RSP.adjust");
  storeRegister(callerBuilder, rsp, adjustedRsp, "RSP");
  llvm::Value *outgoing = callerBuilder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "outgoing.slot");
  callerBuilder.CreateStore(llvm::ConstantInt::get(i32Type, 0x12345678),
                            outgoing);
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "overlapping stack parameter test left boundary nodes");
  callee = module.getFunction("overlap_stack_callee");
  caller = module.getFunction("overlap_stack_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "overlapping stack parameter functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1,
                 "overlapping stack reads were not merged into one parameter");
    if (callee->arg_size() == 1) {
      ok &= expect(callee->getArg(0)->getType()->isIntegerTy(32),
                   "merged stack parameter is not the widest i32 slot");
      ok &= expect(callee->getArg(0)->getName() == "stack+8.arg",
                   "merged stack parameter was duplicated");
    }
    const llvm::StoreInst *wideStore = findStoreToGlobal(*callee, wideSink);
    ok &= expect(wideStore != nullptr &&
                     wideStore->getValueOperand() == callee->getArg(0),
                 "wide stack read did not use the merged argument");
    const llvm::StoreInst *narrowStore = findStoreToGlobal(*callee, narrowSink);
    const auto *narrowValue =
        narrowStore == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::TruncInst>(narrowStore->getValueOperand());
    ok &= expect(narrowValue != nullptr &&
                     narrowValue->getOperand(0) == callee->getArg(0),
                 "narrow stack read was not extracted from the merged argument");
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "overlapping stack parameter test kept a %RSP.entry load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after overlapping stack params test");
}

// callee 原地修改 [RSP_entry+8] 再读回：必须插入局部 alloca 承载形参初始
// 值并把该区间的 load/store 全部改到 alloca，读回值必须是修改后的值。
bool testMutatedIncomingStackParamRewritesLoadsAndStoresToLocalAlloca() {
  llvm::LLVMContext context;
  llvm::Module module("interface-mutated-stack-param", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mutated_stack_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mutated_stack_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *calleeAddress = calleeBuilder.CreateAdd(
      calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.address");
  llvm::Value *calleePointer =
      calleeBuilder.CreateIntToPtr(calleeAddress, ptrType);
  llvm::Value *incoming =
      calleeBuilder.CreateLoad(i32Type, calleePointer, "stack.arg.old");
  llvm::Value *updated = calleeBuilder.CreateAdd(
      incoming, llvm::ConstantInt::get(i32Type, 5), "stack.arg.updated");
  calleeBuilder.CreateStore(updated, calleePointer);
  llvm::Value *readBack =
      calleeBuilder.CreateLoad(i32Type, calleePointer, "stack.arg.back");
  calleeBuilder.CreateStore(readBack, sink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mutated_stack_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::AllocaInst *frame = callerBuilder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 16), nullptr, "notdec_stack.native");
  callerBuilder.CreateCall(keep, {frame});
  llvm::Value *callerRsp =
      loadRegister(callerBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *adjustedRsp = callerBuilder.CreateSub(
      callerRsp, llvm::ConstantInt::get(i64Type, 8), "RSP.adjust");
  storeRegister(callerBuilder, rsp, adjustedRsp, "RSP");
  llvm::Value *outgoing = callerBuilder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "outgoing.slot");
  callerBuilder.CreateStore(llvm::ConstantInt::get(i32Type, 7), outgoing);
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "mutated stack parameter test left boundary nodes");
  callee = module.getFunction("mutated_stack_callee");
  caller = module.getFunction("mutated_stack_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "mutated stack parameter functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1,
                 "mutated incoming stack parameter was not materialized");
    if (callee->arg_size() == 1) {
      ok &= expect(callee->getArg(0)->getName() == "stack+8.arg",
                   "mutated stack parameter has the wrong name");
    }
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*callee, sink);
    const auto *updated =
        sinkStore == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::BinaryOperator>(
                  sinkStore->getValueOperand());
    const bool addsFive =
        updated != nullptr && updated->getOpcode() == llvm::Instruction::Add &&
        ((updated->getOperand(0) == callee->getArg(0) &&
          llvm::isa<llvm::ConstantInt>(updated->getOperand(1))) ||
         (updated->getOperand(1) == callee->getArg(0) &&
          llvm::isa<llvm::ConstantInt>(updated->getOperand(0))));
    ok &= expect(addsFive,
                 "read-back value is not the modified stack parameter");
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "mutated stack parameter test kept a %RSP.entry load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after mutated stack param test");
}

// 用户外部原型端到端：interr 的 noreturn 截断 call 之后的 clobber；qfree 的
// void 原型让外部声明与析构根函数都保持 void，且不产生 RAX 返回路径。
bool testUserExternalPrototypeNoreturnAndVoid() {
  llvm::LLVMContext context;
  llvm::Module module("interface-user-external-prototypes", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "external_proto_sink");

  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::Function *interr = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "interr", module);
  llvm::Function *qfree = llvm::Function::Create(
      llvm::FunctionType::get(i64Type, {}, false),
      llvm::GlobalValue::ExternalLinkage, "qfree", module);
  llvm::Function *declaredNoReturn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "declared_noreturn", module);
  declaredNoReturn->setDoesNotReturn();

  llvm::Function *noReturnCaller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "call_interr", module);
  llvm::BasicBlock *noReturnEntry =
      llvm::BasicBlock::Create(context, "entry", noReturnCaller);
  llvm::IRBuilder<> noReturnBuilder(noReturnEntry);
  noReturnBuilder.CreateCall(interr,
                             {llvm::ConstantInt::get(i64Type, 3)});
  noReturnBuilder.CreateStore(
      loadRegister(noReturnBuilder, rax, "RAX", "interr.clobber"), sink);
  noReturnBuilder.CreateRetVoid();

  llvm::Function *attributeCaller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "call_declared_noreturn", module);
  llvm::BasicBlock *attributeEntry =
      llvm::BasicBlock::Create(context, "entry", attributeCaller);
  llvm::IRBuilder<> attributeBuilder(attributeEntry);
  attributeBuilder.CreateCall(declaredNoReturn);
  attributeBuilder.CreateStore(
      loadRegister(attributeBuilder, rax, "RAX", "attr.clobber"), sink);
  attributeBuilder.CreateRetVoid();

  llvm::Function *destructor = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "qfree_dtor", module);
  llvm::BasicBlock *destructorEntry =
      llvm::BasicBlock::Create(context, "entry", destructor);
  llvm::IRBuilder<> destructorBuilder(destructorEntry);
  storeRegister(destructorBuilder, rdi,
                llvm::ConstantInt::get(i64Type, 0x1000), "RDI");
  destructorBuilder.CreateCall(qfree);
  destructorBuilder.CreateRetVoid();

  notdec::bin2llvm::NativeExternalPrototype interrPrototype;
  interrPrototype.FixedArgs = 1;
  interrPrototype.NoReturn = true;
  interrPrototype.MaxReturnRegisters = 0;
  notdec::bin2llvm::NativeExternalPrototype qfreePrototype;
  qfreePrototype.FixedArgs = 1;
  qfreePrototype.MaxReturnRegisters = 0;
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  prototypes["interr"] = interrPrototype;
  prototypes["qfree"] = qfreePrototype;

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.ExternalPrototypes = prototypes;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.ExternalPrototypes = prototypes;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = prototypes;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(demand.IrUnchanged,
                   "user prototype demand analysis modified the module");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "user prototype rewrite left boundary nodes");
  noReturnCaller = module.getFunction("call_interr");
  attributeCaller = module.getFunction("call_declared_noreturn");
  destructor = module.getFunction("qfree_dtor");
  qfree = module.getFunction("qfree");
  ok &= expect(noReturnCaller != nullptr && attributeCaller != nullptr &&
                   destructor != nullptr && qfree != nullptr,
               "user prototype functions are missing");
  if (noReturnCaller != nullptr) {
    bool hasClobber = false;
    for (llvm::BasicBlock &block : *noReturnCaller) {
      for (llvm::Instruction &inst : block) {
        hasClobber |= instructionTouchesRegister(inst, rax);
      }
    }
    ok &= expect(!hasClobber,
                 "noreturn interr did not truncate the post-call RAX clobber");
  }
  if (attributeCaller != nullptr) {
    bool hasClobber = false;
    for (llvm::BasicBlock &block : *attributeCaller) {
      for (llvm::Instruction &inst : block) {
        hasClobber |= instructionTouchesRegister(inst, rax);
      }
    }
    ok &= expect(!hasClobber,
                 "doesNotReturn attribute did not truncate the post-call clobber");
  }
  if (qfree != nullptr) {
    ok &= expect(qfree->getReturnType()->isVoidTy(),
                 "void qfree prototype still returns a value");
    ok &= expect(qfree->getFunctionType()->getNumParams() == 1 &&
                     qfree->getArg(0)->getType()->isIntegerTy(64),
                 "void qfree prototype lost its pointer argument");
  }
  if (destructor != nullptr) {
    ok &= expect(destructor->getReturnType()->isVoidTy(),
                 "qfree destructor root did not recover void");
    llvm::CallBase *call = findCallTo(*destructor, "qfree");
    ok &= expect(call != nullptr && call->getType()->isVoidTy(),
                 "qfree call site was not rewritten to void");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "qfree call site does not pass exactly one argument");
  }
  ok &= expect(countLoadsOfGlobal(module, rax) == 0,
               "user prototypes left a RAX register read");
  return ok && verifyOk(module,
                        "module failed verifier after user prototype test");
}

// 用户 signature pin：Phase 2/3 都必须按 pin 精确钉死返回宽度与 void。
bool testPinnedSignaturesEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-pinned-signatures", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "pin_interface_sink");

  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto makeRoot = [&](llvm::StringRef name,
                      uint64_t returnConstant) -> llvm::Function * {
    llvm::Function *root = llvm::Function::Create(
        llvm::FunctionType::get(voidType, {}, false),
        llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", root);
    llvm::IRBuilder<> builder(entry);
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "pin.arg"), sink);
    storeRegister(builder, rax,
                  llvm::ConstantInt::get(i64Type, returnConstant), "RAX");
    builder.CreateRetVoid();
    return root;
  };
  makeRoot("pinned_i8_root", 1);
  makeRoot("pinned_void_root", 7);

  notdec::bin2llvm::NativeSignaturePin i8Pin;
  i8Pin.Params.push_back(notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  i8Pin.Returns.push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RAX", 8});
  notdec::bin2llvm::NativeSignaturePin voidPin;
  voidPin.Params.push_back(notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["pinned_i8_root"] = i8Pin;
  demandOptions.PinnedSignatures["pinned_void_root"] = voidPin;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(demand.IrUnchanged,
                   "pinned interface demand analysis modified the module");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "pinned interface rewrite left boundary nodes");
  llvm::Function *i8Root = module.getFunction("pinned_i8_root");
  llvm::Function *voidRoot = module.getFunction("pinned_void_root");
  ok &= expect(i8Root != nullptr && voidRoot != nullptr,
               "pinned root functions are missing");
  if (i8Root != nullptr) {
    ok &= expect(i8Root->getReturnType()->isIntegerTy(8),
                 "pinned i8 root was not narrowed to an i8 return");
    ok &= expect(i8Root->arg_size() == 1 &&
                     i8Root->getArg(0)->getType()->isIntegerTy(64),
                 "pinned i8 root did not keep exactly one i64 RDI parameter");
  }
  if (voidRoot != nullptr) {
    ok &= expect(voidRoot->getReturnType()->isVoidTy(),
                 "pinned empty Returns did not force a void return");
    ok &= expect(voidRoot->arg_size() == 1 &&
                     voidRoot->getArg(0)->getType()->isIntegerTy(64),
                 "pinned void root did not keep exactly one i64 RDI parameter");
  }
  return ok && verifyOk(module,
                        "module failed verifier after pinned signature test");
}

// CallsiteHints vararg_int_args=0：多余整数尾巴既不进入 Phase 2 初始观察值，
// 也不进入 Phase 3 调用实参；临时 metadata 必须从最终 IR 清除。
bool testCallsiteVarArgHintIntZeroEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-callsite-vararg-hint", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "vararg_hint_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_vararg_hint", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, llvm::ConstantInt::get(i64Type, 42),
                "RSI");
  llvm::Value *tail = builder.CreateAdd(
      loadRegister(builder, fixture.Rdx, "RDX", "tail.base"),
      llvm::ConstantInt::get(i64Type, 1), "tail");
  storeRegister(builder, fixture.Rdx, tail, "RDX");
  storeRegister(builder, fixture.Rax,
                llvm::ConstantInt::get(i64Type, 0), "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "caller_vararg_hint";
  hint.Callee = "vararg_hint_callee";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.VarArgIntArgs = 0;
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints.push_back(hint);
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  bool tailEntryDemanded = false;
  for (const auto &function : demand.Functions) {
    if (function.FunctionName != "caller_vararg_hint") {
      continue;
    }
    auto regIt = function.Registers.find("RDX");
    if (regIt != function.Registers.end()) {
      tailEntryDemanded = !regIt->second.EntryDemanded.isZero();
    }
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints.push_back(hint);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(demand.IrUnchanged,
                   "vararg hint demand analysis modified the module");
  ok &= expect(!tailEntryDemanded,
               "vararg_int_args=0 tail was still observed by Phase 2");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "vararg hint rewrite left boundary nodes");
  caller = module.getFunction("caller_vararg_hint");
  llvm::Function *callee = module.getFunction("vararg_hint_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "vararg_hint_callee") : nullptr;
  ok &= expect(caller != nullptr && callee != nullptr && call != nullptr,
               "vararg hint callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "vararg hint callee lost its fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "vararg_int_args=0 still passed extra integer tails");
  ok &= expect(!moduleHasInstructionMetadata(module,
                                             "notdec.callsite_vararg_hint"),
               "!notdec.callsite_vararg_hint survived the final IR");
  return ok && verifyOk(module,
                        "module failed verifier after vararg callsite hint");
}

// CallsiteHints 间接调用：params 精确给实参，returns 精确给返回槽；显式空
// returns 强制 void，且不能被保守返回槽补全。
bool testCallsiteIndirectParamsAndReturnsEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-callsite-indirect-hint", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RAX");
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *functionPointer = new llvm::GlobalVariable(
      module, pointerType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_hint_fp");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "indirect_hint_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1000), "RDI");
  builder.CreateCall(llvm::FunctionType::get(voidType, {}, false),
                     functionPointer, {});
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x2000), "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 0x3000), "RSI");
  builder.CreateCall(llvm::FunctionType::get(i64Type, {}, false),
                     functionPointer, {});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint withReturn;
  withReturn.Caller = "indirect_hint_caller";
  withReturn.Block = "entry";
  withReturn.Indirect = true;
  withReturn.Occurrence = 0;
  withReturn.Params = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RDI", 64}};
  withReturn.Returns = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RAX", 64}};
  notdec::bin2llvm::NativeCallsiteHint explicitVoid;
  explicitVoid.Caller = "indirect_hint_caller";
  explicitVoid.Block = "entry";
  explicitVoid.Indirect = true;
  explicitVoid.Occurrence = 1;
  explicitVoid.Params = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RDI", 64}, {"RSI", 64}};
  explicitVoid.Returns =
      std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{};

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {withReturn, explicitVoid};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(demand.IrUnchanged,
                   "indirect hint demand analysis modified the module");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "indirect hint rewrite left boundary nodes");
  caller = module.getFunction("indirect_hint_caller");
  std::vector<llvm::CallBase *> calls;
  if (caller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledOperand() == functionPointer) {
        calls.push_back(call);
      }
    }
  }
  ok &= expect(calls.size() == 2,
               "indirect hint callsites were not both rewritten");
  if (calls.size() == 2) {
    ok &= expect(calls[0]->getFunctionType()->getReturnType()->isIntegerTy(64),
                 "indirect hint non-empty returns was not applied");
    ok &= expect(calls[0]->arg_size() == 1,
                 "indirect hint params did not override the first callsite");
    ok &= expect(calls[1]->getFunctionType()->getReturnType()->isVoidTy(),
                 "explicit empty indirect returns did not force void");
    ok &= expect(calls[1]->arg_size() == 2,
                 "indirect hint params did not override the second callsite");
  }
  return ok && verifyOk(
                   module, "module failed verifier after indirect callsite hint");
}

// 外部函数声明第 3 个固定输入槽 RDX 的值直接来自前一次内部调用 pair_callee
// 的 RDX 返回值：Phase 1 的证据和 Phase 3 的调用点都不允许把这条 call_out
// 来源当成 clobber 丢掉，否则 RDX 实参退化成 %RDX.arg.gap_read。
bool testExternalFixedArgumentFromPriorCallRdx() {
  llvm::LLVMContext context;
  llvm::Module module("interface-external-fixed-prior-call-rdx", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *pairSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "external_fixed_pair_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *pair = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pair_callee", module);
  llvm::IRBuilder<> pairBuilder(
      llvm::BasicBlock::Create(context, "entry", pair));
  storeRegister(pairBuilder, rax, llvm::ConstantInt::get(i64Type, 0x1111),
                "RAX");
  storeRegister(pairBuilder, rdx, llvm::ConstantInt::get(i64Type, 0x2222),
                "RDX");
  pairBuilder.CreateRetVoid();

  const llvm::StringRef externalName =
      "_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_";
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, externalName, module);

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_pair_as_external_arg",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  // 外部调用的第 1/2/4 实参是本地定义值；RDX（第 3 实参）保持 pair_callee
  // 的返回值，不重写。
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 2), "RSI");
  storeRegister(builder, rcx, llvm::ConstantInt::get(i64Type, 4), "RCX");
  builder.CreateCall(pair);
  // 观察 RAX，保证 pair_callee 同时返回 RAX/RDX 两个槽。
  builder.CreateStore(loadRegister(builder, rax, "RAX", "pair.rax"), pairSink);
  builder.CreateCall(external);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(demand.IrUnchanged,
                   "external fixed argument demand analysis modified the IR");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "external fixed argument rewrite left boundary nodes");
  pair = module.getFunction("pair_callee");
  caller = module.getFunction("call_pair_as_external_arg");
  external = module.getFunction(externalName);
  ok &= expect(pair != nullptr && caller != nullptr && external != nullptr,
               "pair/external caller functions are missing");
  if (pair == nullptr || caller == nullptr || external == nullptr) {
    return false;
  }

  auto *pairReturns = llvm::dyn_cast<llvm::StructType>(pair->getReturnType());
  ok &= expect(pairReturns != nullptr && pairReturns->getNumElements() == 2,
               "pair_callee did not recover an RAX/RDX return pair");
  if (pairReturns != nullptr && pairReturns->getNumElements() == 2) {
    for (unsigned index = 0; index < 2; ++index) {
      ok &= expect(pairReturns->getElementType(index)->isIntegerTy(64),
                   "pair_callee return element is not i64");
    }
  }
  std::optional<unsigned> rdxField;
  if (llvm::MDNode *returns = pair->getMetadata("notdec.register.returns")) {
    for (const llvm::MDOperand &operand : returns->operands()) {
      auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
      if (entry == nullptr || entry->getNumOperands() < 5) {
        continue;
      }
      auto *field = llvm::mdconst::dyn_extract<llvm::ConstantInt>(
          entry->getOperand(0));
      auto *unitName =
          llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(2));
      if (field != nullptr && unitName != nullptr &&
          unitName->getString() == "RDX") {
        rdxField = static_cast<unsigned>(field->getZExtValue());
      }
    }
  }
  ok &= expect(rdxField.has_value(),
               "pair_callee has no RDX return slot metadata");

  llvm::CallBase *call = findCallTo(*caller, externalName);
  ok &= expect(call != nullptr, "external Rb_tree call disappeared");
  if (call != nullptr) {
    ok &= expect(call->arg_size() == 4,
                 "external fixed-argument call did not keep four arguments");
    if (call->arg_size() == 4) {
      auto *extract =
          llvm::dyn_cast<llvm::ExtractValueInst>(call->getArgOperand(2));
      ok &= expect(extract != nullptr,
                   "external fixed RDX argument is not a pair field extract");
      if (extract != nullptr) {
        ok &= expect(extract->getNumIndices() == 1 &&
                         rdxField.has_value() &&
                         extract->getIndices().front() == *rdxField,
                     "external fixed RDX argument is not pair_callee's RDX "
                     "return field");
        auto *pairCall =
            llvm::dyn_cast<llvm::CallBase>(extract->getAggregateOperand());
        ok &= expect(pairCall != nullptr &&
                         pairCall->getCalledFunction() == pair,
                     "external fixed RDX argument does not come from "
                     "pair_callee");
      }
    }
  }
  ok &= expect(countLoadsOfGlobal(module, rdx) == 0,
               "external fixed RDX argument left an @RDX register read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after external fixed argument test");
}

// Phase 2 的 EntryObserved 必须跟着重建后的 Function 对象走：重建前缓存的
// Function* 键已经失配，buildEntryValue 要按函数名回退。只观察低 32 位的
// 64 位入口值不能再为死位 [32:64) 生成 gap 的 partial_read（即使它后面会被
// InstCombine 消掉，FallbackRegisterReads 也已记录这次失败）。
bool testEntryObservedLowBitsAfterFunctionRebuild() {
  llvm::LLVMContext context;
  llvm::Module module("interface-entry-observed-rebuild", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RCX"});
  auto *i32Type = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "entry_observed_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "entry_observed_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *wide = loadRegister(builder, rcx, "RCX", "entry.wide");
  llvm::Value *low = builder.CreateTrunc(wide, i32Type, "entry.low");
  builder.CreateStore(low, sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  bool observedLow32 = false;
  for (const auto &functionFacts : demand.Functions) {
    if (functionFacts.FunctionName != "entry_observed_user") {
      continue;
    }
    auto regIt = functionFacts.Registers.find("RCX");
    if (regIt != functionFacts.Registers.end()) {
      observedLow32 =
          regIt->second.EntryObserved == llvm::APInt(64, 0xFFFFFFFFULL);
    }
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("entry_observed_user");
  bool ok = expect(function != nullptr,
                   "entry-observed rebuild function is missing");
  ok &= expect(observedLow32,
               "Phase 2 did not narrow RCX EntryObserved to the low 32 bits");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "entry-observed rebuild left boundary nodes");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(countPartialReadCalls(*function, rcx, 32, 32) == 0,
               "dead high RCX bits still produced a [32:32] gap read");
  ok &= expect(!hasPartialReadCall(*function),
               "entry-observed rebuild left a partial register read");
  ok &= expect(!hasRegisterLoad(*function, "RCX"),
               "entry-observed rebuild left a raw RCX load");
  ok &= expect(summary.FallbackRegisterReads == 0,
               "entry-observed rebuild generated a fallback register read");
  return ok && verifyOk(module,
                        "module failed verifier after entry-observed rebuild");
}

// 多前驱分支各自写不同实参值：单支配 store 快速路径必须返回 nullptr，
// 但调用点前的每条路径都完整覆盖了槽字节，允许从帧里 load 当前值。
// 两条相邻 i64 store 拼 i128、以及 [24,40) 内部的 i64 子字段读必须合并进
// 外层 i128 栈形参，并由 lshr + trunc 提取。
bool testMultiWriteAndOverlappingStackArgsRecovered() {
  llvm::LLVMContext context;
  llvm::Module module("interface-multi-write-stack-args", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *branchSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_write_branch_sink");
  auto *wideSinkA = new llvm::GlobalVariable(
      module, i128Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_write_wide_sink_a");
  auto *wideSinkB = new llvm::GlobalVariable(
      module, i128Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_write_wide_sink_b");
  auto *narrowSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_write_narrow_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  auto addStackLoad = [&](llvm::IRBuilder<> &builder, llvm::Function *owner,
                          uint64_t offset, llvm::Type *type,
                          llvm::StringRef name) {
    (void)owner;
    llvm::Value *sp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *address = builder.CreateAdd(
        sp, llvm::ConstantInt::get(i64Type, offset), "stack.arg.address");
    llvm::Value *pointer = builder.CreateIntToPtr(address, ptrType);
    return builder.CreateLoad(type, pointer, name);
  };

  llvm::Function *branchCallee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "multi_write_branch_callee",
      module);
  {
    llvm::IRBuilder<> cb(
        llvm::BasicBlock::Create(context, "entry", branchCallee));
    llvm::Value *argument =
        addStackLoad(cb, branchCallee, 8, i64Type, "stack.arg.branch");
    cb.CreateStore(argument, branchSink);
    cb.CreateRetVoid();
  }

  llvm::Function *branchCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "multi_write_branch_caller",
      module);
  llvm::BasicBlock *branchEntry =
      llvm::BasicBlock::Create(context, "entry", branchCaller);
  llvm::BasicBlock *branchLeft =
      llvm::BasicBlock::Create(context, "left", branchCaller);
  llvm::BasicBlock *branchRight =
      llvm::BasicBlock::Create(context, "right", branchCaller);
  llvm::BasicBlock *branchMerge =
      llvm::BasicBlock::Create(context, "merge", branchCaller);
  {
    llvm::IRBuilder<> cb(branchEntry);
    llvm::AllocaInst *frame = cb.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    cb.CreateCall(keep, {frame});
    llvm::Value *sp = loadRegister(cb, rsp, "RSP", "RSP.entry");
    llvm::Value *adjusted = cb.CreateSub(
        sp, llvm::ConstantInt::get(i64Type, 56), "RSP.adjust");
    storeRegister(cb, rsp, adjusted, "RSP");
    llvm::Value *conditionValue =
        loadRegister(cb, rdi, "RDI", "branch.condition");
    cb.CreateCondBr(
        cb.CreateICmpNE(conditionValue, llvm::ConstantInt::get(i64Type, 0),
                        "branch.take"),
        branchLeft, branchRight);

    llvm::IRBuilder<> lb(branchLeft);
    llvm::Value *leftSlot = lb.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "branch.left.slot");
    lb.CreateStore(llvm::ConstantInt::get(i64Type, 0x1111), leftSlot);
    lb.CreateBr(branchMerge);

    llvm::IRBuilder<> rb(branchRight);
    llvm::Value *rightSlot = rb.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "branch.right.slot");
    rb.CreateStore(llvm::ConstantInt::get(i64Type, 0x2222), rightSlot);
    rb.CreateBr(branchMerge);

    llvm::IRBuilder<> mb(branchMerge);
    mb.CreateCall(branchCallee);
    mb.CreateRetVoid();
  }

  llvm::Function *pairCallee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "multi_write_pair_callee",
      module);
  {
    llvm::IRBuilder<> cb(
        llvm::BasicBlock::Create(context, "entry", pairCallee));
    llvm::Value *wideA =
        addStackLoad(cb, pairCallee, 8, i128Type, "stack.arg.wide.a");
    cb.CreateStore(wideA, wideSinkA);
    llvm::Value *wideB =
        addStackLoad(cb, pairCallee, 24, i128Type, "stack.arg.wide.b");
    cb.CreateStore(wideB, wideSinkB);
    llvm::Value *narrow =
        addStackLoad(cb, pairCallee, 32, i64Type, "stack.arg.narrow");
    cb.CreateStore(narrow, narrowSink);
    cb.CreateRetVoid();
  }

  llvm::Function *pairCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "multi_write_pair_caller",
      module);
  {
    llvm::IRBuilder<> cb(
        llvm::BasicBlock::Create(context, "entry", pairCaller));
    llvm::AllocaInst *frame = cb.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    cb.CreateCall(keep, {frame});
    llvm::Value *sp = loadRegister(cb, rsp, "RSP", "RSP.entry");
    llvm::Value *adjusted = cb.CreateSub(
        sp, llvm::ConstantInt::get(i64Type, 64), "RSP.adjust");
    storeRegister(cb, rsp, adjusted, "RSP");
    for (unsigned index = 0; index < 5; ++index) {
      llvm::Value *slot = cb.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, index * 8),
          "pair.slot." + llvm::Twine(index));
      cb.CreateStore(
          llvm::ConstantInt::get(i64Type, 0x10 + index * 0x10), slot);
    }
    cb.CreateCall(pairCallee);
    cb.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "multi-write stack argument test left boundary nodes");
  ok &= expect(summary.MissingArgs == 0,
               "multi-write stack argument test filled a missing argument");
  branchCallee = module.getFunction("multi_write_branch_callee");
  branchCaller = module.getFunction("multi_write_branch_caller");
  pairCallee = module.getFunction("multi_write_pair_callee");
  pairCaller = module.getFunction("multi_write_pair_caller");
  ok &= expect(branchCallee != nullptr && branchCaller != nullptr &&
                   pairCallee != nullptr && pairCaller != nullptr,
               "multi-write stack argument functions are missing");
  if (branchCallee != nullptr) {
    ok &= expect(branchCallee->arg_size() == 1,
                 "multi-predecessor stack write did not recover one argument");
    if (branchCallee->arg_size() == 1) {
      ok &= expect(branchCallee->getArg(0)->getType()->isIntegerTy(64),
                   "multi-predecessor stack argument is not i64");
    }
  }
  if (pairCallee != nullptr) {
    ok &= expect(pairCallee->arg_size() == 2,
                 "adjacent stores / overlapping subfields did not merge into "
                 "two wide stack arguments");
    if (pairCallee->arg_size() == 2) {
      ok &= expect(pairCallee->getArg(0)->getType()->isIntegerTy(128) &&
                       pairCallee->getArg(1)->getType()->isIntegerTy(128),
                   "merged stack arguments are not i128 slots");
      const llvm::StoreInst *wideA = findStoreToGlobal(*pairCallee, wideSinkA);
      const llvm::StoreInst *wideB = findStoreToGlobal(*pairCallee, wideSinkB);
      ok &= expect(wideA != nullptr &&
                       wideA->getValueOperand() == pairCallee->getArg(0),
                   "first wide stack read did not use the merged argument");
      ok &= expect(wideB != nullptr &&
                       wideB->getValueOperand() == pairCallee->getArg(1),
                   "second wide stack read did not use the merged argument");
      const llvm::StoreInst *narrow =
          findStoreToGlobal(*pairCallee, narrowSink);
      auto *trunc =
          narrow == nullptr
              ? nullptr
              : llvm::dyn_cast<llvm::TruncInst>(narrow->getValueOperand());
      auto *shift =
          trunc == nullptr
              ? nullptr
              : llvm::dyn_cast<llvm::BinaryOperator>(trunc->getOperand(0));
      ok &= expect(trunc != nullptr && shift != nullptr &&
                       shift->getOpcode() == llvm::Instruction::LShr &&
                       shift->getOperand(0) == pairCallee->getArg(1),
                   "contained i64 subfield was not extracted from the wide "
                   "stack argument");
    }
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "multi-write stack argument test kept a %RSP.entry load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after multi-write stack args test");
}

// Phase 3 的 callee-saved 死保存链：load 只能看它之前的到达写，不能被
// 尾合块（load 之后）对同槽的局部变量复用写污染；保存值可以是
// ZExt/Trunc/Or/Shl/LShr 的位拆分重组。这里同时保留一条普通常量 store，
// 确认清理只删已证保留的保存链。
bool testReachingSaveSkipsLaterSlotReuseAndRebuildsBits() {
  llvm::LLVMContext context;
  llvm::Module module("interface-reaching-frame-save", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "reaching_frame_escape", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "reaching_frame_save",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *tail =
      llvm::BasicBlock::Create(context, "tail", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *lowSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "low.slot");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x1234), lowSlot);
  llvm::Value *rbxEntry = loadRegister(builder, rbx, "RBX", "entry.rbx");
  llvm::Value *savedSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 80), "saved.slot");
  builder.CreateStore(rbxEntry, savedSlot);
  llvm::Value *rebuiltSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 88), "rebuilt.slot");
  // 第二条多跳保存链：直接把 RBX 再存到另一个安全槽，Phase 3 必须和
  // 第一条链一起清掉。
  builder.CreateStore(rbxEntry, rebuiltSlot);
  builder.CreateBr(tail);

  builder.SetInsertPoint(tail);
  llvm::Value *reloaded = builder.CreateLoad(i64Type, savedSlot, "saved.reload");
  llvm::Value *resavedSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 96), "resaved.slot");
  builder.CreateStore(reloaded, resavedSlot);
  // 弹栈之后同一槽被复用作普通局部变量：它发生在 reload 之后，不能成为
  // reload 的到达写。
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x5678), savedSlot);
  llvm::Value *lowAddress =
      builder.CreatePtrToInt(lowSlot, i64Type, "low.address");
  builder.CreateCall(escapeSink, {lowAddress});
  builder.CreateRetVoid();

  // 32 位位拆分重组的保存链（ZExt/Trunc/Or/Shl/LShr）：未逃逸帧上两条
  // 保存 store 都没有读者，整条链（含入口读）必须被删干净。
  llvm::Function *bitFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "bit_rebuilt_frame_save",
      module);
  llvm::BasicBlock *bitEntry =
      llvm::BasicBlock::Create(context, "entry", bitFunction);
  llvm::IRBuilder<> bb(bitEntry);
  llvm::AllocaInst *bitFrame = bb.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  bb.CreateCall(keep, {bitFrame});
  llvm::Value *bitSavedSlot = bb.CreateInBoundsGEP(
      i8Type, bitFrame, llvm::ConstantInt::get(i64Type, 80), "bit.saved.slot");
  bb.CreateStore(loadRegister(bb, rbx, "RBX", "bit.entry.rbx"),
                 bitSavedSlot);
  llvm::Value *bitReload =
      bb.CreateLoad(i64Type, bitSavedSlot, "bit.saved.reload");
  llvm::Value *bitPart1 = bb.CreateShl(
      bitReload, llvm::ConstantInt::get(i64Type, 8), "bit.part.shl");
  llvm::Value *bitPart2 = bb.CreateLShr(
      bitReload, llvm::ConstantInt::get(i64Type, 48), "bit.part.lshr");
  llvm::Value *bitRebuilt = bb.CreateOr(bitPart1, bitPart2, "bit.rebuilt");
  llvm::Value *bitRebuiltSlot = bb.CreateInBoundsGEP(
      i8Type, bitFrame, llvm::ConstantInt::get(i64Type, 88),
      "bit.rebuilt.slot");
  bb.CreateStore(bitRebuilt, bitRebuiltSlot);
  bb.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("reaching_frame_save");
  bool ok = expect(function != nullptr, "reaching frame save function is missing");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "reaching frame save test left boundary nodes");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(!hasRegisterLoad(*function, "RBX"),
               "reaching save chain kept an RBX entry read");
  ok &= expect(!hasRegisterStore(*function, "RBX"),
               "reaching save chain kept an RBX register write");
  bool lowStoreFound = false;
  bool reuseStoreFound = false;
  bool resavedStoreFound = false;
  unsigned remainingStores = 0;
  for (const llvm::Instruction &inst : llvm::instructions(*function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    ++remainingStores;
    const auto *value =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (value == nullptr) {
      resavedStoreFound = true;
      continue;
    }
    lowStoreFound |= value->getZExtValue() == 0x1234;
    reuseStoreFound |= value->getZExtValue() == 0x5678;
  }
  ok &= expect(lowStoreFound,
               "ordinary store in the escaped low frame buffer was deleted");
  ok &= expect(reuseStoreFound,
               "later local reuse store on the old save slot was deleted");
  ok &= expect(!resavedStoreFound,
               "dead multi-hop re-save survived the reaching-write cleanup");
  ok &= expect(remainingStores == 2,
               "dead multi-hop frame save stores were not fully erased");

  bitFunction = module.getFunction("bit_rebuilt_frame_save");
  ok &= expect(bitFunction != nullptr,
               "bit-reassembled frame save function is missing");
  if (bitFunction != nullptr) {
    ok &= expect(!hasRegisterLoad(*bitFunction, "RBX"),
                 "bit-reassembled save chain kept an RBX entry read");
    ok &= expect(!hasRegisterStore(*bitFunction, "RBX"),
                 "bit-reassembled save chain kept an RBX register write");
    unsigned remainingStores = 0;
    for (const llvm::Instruction &inst : llvm::instructions(*bitFunction)) {
      remainingStores += llvm::isa<llvm::StoreInst>(inst) ? 1 : 0;
    }
    ok &= expect(remainingStores == 0,
                 "bit-reassembled save chain left frame stores behind");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after reaching frame save test");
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
  ok &= testAlignedReturnValueNotDroppedByAddCarry();
  ok &= testHighBitReturnMaskKeepsReturnSlot();
  ok &= testSparseDemandedMaskDoesNotWidenToI64();
  ok &= testHighBitMaskTestKeepsEntryParameter();
  ok &= testNarrowParameterConnects();
  ok &= testPartialWriteThroughBitsUsePre();
  ok &= testCallOutSinksToSuccessorBlock();
  ok &= testPrologueReloadAfterClobberKeepsEntryParam();
  ok &= testUnknownExternalMultiCallsiteDoesNotInflate();
  ok &= testUnobservedExternalReturnStaysVoid();
  ok &= testKnownVarArgOpenDoesNotPassUntouchedEntry();
  ok &= testInternalVarArgRespectsAlZeroAndSkipsUntouchedZmm();
  ok &= testInternalVarArgPassesFloatWhenAlNonZero();
  ok &= testDuplicateCallsiteIdInSiblingBlocks();
  ok &= testPassthroughToInferredUnknownExternalKeepsEntryParam();
  ok &= testVarArgPassthroughToInferredUnknownExternal();
  ok &= testKnownVoidExternalDeleteStaysVoid();
  ok &= testUdivti3ReturnsRaxAndRdxPair();
  ok &= testEraseDeadCalleeSavedStoreOnEscapedAndICmpFrame();
  ok &= testEraseMultiHopAndColdBlockPreservedCalleeSavedSaves();
  ok &= testInternalVarArgCallSkipsNonParamCallerEntryRegisters();
  ok &= testStdlibRbTreeInsertAndRebalanceIsVoid();
  ok &= testExternalFixedArgumentFromPriorCallRdx();
  ok &= testCallsiteSpOffsetPreservesNonZeroFrameStackArg();
  ok &= testEntryObservedLowBitsAfterFunctionRebuild();
  ok &= testMultiWriteAndOverlappingStackArgsRecovered();
  ok &= testReachingSaveSkipsLaterSlotReuseAndRebuildsBits();
  ok &= testOverlappingStackParamLoadsMergeToWidestSlot();
  ok &= testMutatedIncomingStackParamRewritesLoadsAndStoresToLocalAlloca();
  ok &= testUserExternalPrototypeNoreturnAndVoid();
  ok &= testPinnedSignaturesEndToEnd();
  ok &= testCallsiteVarArgHintIntZeroEndToEnd();
  ok &= testCallsiteIndirectParamsAndReturnsEndToEnd();
  return ok ? 0 : 1;
}
