#include "RegisterTestHarness.h"

#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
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
  // 间接调用（函数指针）没有可推断的 callee shape，寄存器接口必须原样保留。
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
  builder.CreateCall(llvm::FunctionType::get(llvm::Type::getVoidTy(context), {},
                                             false),
                     target);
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
      if (cb->getCalledFunction() == nullptr &&
          !notdec::bin2llvm::parseNativeRegisterBoundary(*cb).has_value()) {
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

} // namespace

int main() {
  bool ok = true;
  ok &= testCrossFunctionInterface();
  ok &= testExternalCallKeepsRegisterInterface();
  ok &= testNarrowParameterConnects();
  ok &= testPartialWriteThroughBitsUsePre();
  ok &= testCallOutSinksToSuccessorBlock();
  ok &= testPrologueReloadAfterClobberKeepsEntryParam();
  return ok ? 0 : 1;
}
