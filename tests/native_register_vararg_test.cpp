#include "RegisterTestHarness.h"
#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"
#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

namespace {

const notdec::bin2llvm::NativeRegisterDemandFunctionFacts *
functionFacts(const notdec::bin2llvm::NativeRegisterDemandSummary &summary,
              llvm::StringRef name) {
  for (const auto &function : summary.Functions) {
    if (function.FunctionName == name) {
      return &function;
    }
  }
  return nullptr;
}

const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *
registerFacts(
    const notdec::bin2llvm::NativeRegisterDemandFunctionFacts &function,
    llvm::StringRef name) {
  auto it = function.Registers.find(name.str());
  return it == function.Registers.end() ? nullptr : &it->second;
}

const notdec::bin2llvm::NativeRegisterDemandShapeFacts *
functionShape(const notdec::bin2llvm::NativeRegisterDemandSummary &summary,
              llvm::StringRef name) {
  for (const auto &shape : summary.Shapes) {
    if (shape.FunctionName == name ||
        shape.FunctionName == ("ext:" + name).str()) {
      return &shape;
    }
  }
  return nullptr;
}

bool moduleHasInstructionMetadata(const llvm::Module &module,
                                  llvm::StringRef name) {
  for (const llvm::Function &function : module) {
    for (const llvm::BasicBlock &block : function) {
      for (const llvm::Instruction &inst : block) {
        if (inst.getMetadata(name) != nullptr) {
          return true;
        }
      }
    }
  }
  return false;
}

bool valueDependsOnArgument(llvm::Value *value, llvm::Argument *argument) {
  std::set<llvm::Value *> seen;
  std::vector<llvm::Value *> worklist{value};
  while (!worklist.empty()) {
    llvm::Value *current = worklist.back();
    worklist.pop_back();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (current == argument) {
      return true;
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(current)) {
      for (llvm::Value *operand : inst->operands()) {
        worklist.push_back(operand);
      }
    }
  }
  return false;
}

bool testI386NativeFrameOutgoingVarArgPrefixIsBound() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-native-frame-vararg-prefix", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  (void)createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *calleeType = llvm::FunctionType::get(i32, {}, true);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "i386_native_frame_vararg", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  auto *stackType = llvm::ArrayType::get(i8, 60);
  llvm::AllocaInst *stack =
      builder.CreateAlloca(stackType, nullptr, "notdec_stack.native");
  llvm::Value *basePointer = builder.CreateInBoundsGEP(
      i8, stack, llvm::ConstantInt::get(i32, 12), "native.arg.base");
  llvm::Value *baseInteger =
      builder.CreatePtrToInt(basePointer, i32, "native.arg.base.int");
  for (auto [delta, value] :
       {std::pair<int, int>{-4, 33}, std::pair<int, int>{-8, 1},
        std::pair<int, int>{-12, 22}}) {
    llvm::Value *argAddress = builder.CreateAdd(
        baseInteger, llvm::ConstantInt::get(i32, delta), "native.arg.addr");
    llvm::Value *argPointer =
        builder.CreateIntToPtr(argAddress, llvm::PointerType::get(context, 0));
    builder.CreateStore(llvm::ConstantInt::get(i32, value), argPointer);
  }
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenFunction =
      module.getFunction("i386_native_frame_vararg");
  if (!expect(rewrittenFunction != nullptr,
              "i386 native frame vararg caller missing")) {
    return false;
  }
  llvm::CallInst *rewritten = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(rewrittenFunction)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == "__fprintf_chk") {
      rewritten = call;
    }
  }
  auto constantArg = [&](unsigned index) -> llvm::ConstantInt * {
    return rewritten == nullptr || rewritten->arg_size() <= index
               ? nullptr
               : llvm::dyn_cast<llvm::ConstantInt>(
                     rewritten->getArgOperand(index));
  };
  llvm::ConstantInt *arg0 = constantArg(0);
  llvm::ConstantInt *arg1 = constantArg(1);
  llvm::ConstantInt *arg2 = constantArg(2);
  return expect(rewritten != nullptr,
                "i386 native frame vararg call missing") &&
         expect(rewritten->arg_size() >= 3,
                "i386 native frame vararg fixed prefix was not rewritten") &&
         expect(arg0 != nullptr && arg0->getZExtValue() == 22,
                "i386 native frame vararg first stack arg was not bound") &&
         expect(arg1 != nullptr && arg1->getZExtValue() == 1,
                "i386 native frame vararg second stack arg was not bound") &&
         expect(arg2 != nullptr && arg2->getZExtValue() == 33,
                "i386 native frame vararg third stack arg was not bound") &&
         expect(summary.CallArgStoresMarked == 3,
                "i386 native frame vararg stores were not marked") &&
         verifyOk(module,
                  "module failed verifier after native frame vararg rewrite");
}

bool testI386NativeFrameOutgoingFloatVarArgIsWidened() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-native-frame-float-vararg", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *doubleTy = llvm::Type::getDoubleTy(context);
  llvm::GlobalVariable *espGlobal =
      createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *calleeType = llvm::FunctionType::get(i32, {}, true);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "i386_native_frame_float_vararg", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  // The outgoing area is 16 bytes and sits at the bottom of a 48-byte
  // frame; mirror the real caller by keeping ESP 48 bytes below entry so the
  // cspec entry-SP slots line up with the alloca offsets.
  auto *stackType = llvm::ArrayType::get(i8, 48);
  llvm::AllocaInst *stack =
      builder.CreateAlloca(stackType, nullptr, "notdec_stack.native");
  llvm::Value *entryEsp = builder.CreateLoad(i32, espGlobal, "ESP.entry");
  llvm::Value *frameEsp = builder.CreateSub(
      entryEsp, llvm::ConstantInt::get(i32, 48), "ESP.frame");
  builder.CreateStore(frameEsp, espGlobal);
  llvm::Value *basePointer = builder.CreateInBoundsGEP(
      i8, stack, llvm::ConstantInt::get(i32, 12), "native.arg.base");
  llvm::Value *baseInteger =
      builder.CreatePtrToInt(basePointer, i32, "native.arg.base.int");
  auto stackPointer = [&](int delta) {
    llvm::Value *address = builder.CreateAdd(
        baseInteger, llvm::ConstantInt::get(i32, delta), "native.arg.addr");
    return builder.CreateIntToPtr(address, llvm::PointerType::get(context, 0));
  };
  // The double occupies the highest vararg grid slot (8 bytes in a 4-byte
  // grid); the three fixed i32 arguments sit below it.
  builder.CreateStore(llvm::ConstantFP::get(doubleTy, 3.14), stackPointer(0));
  for (auto [delta, value] :
       {std::pair<int, int>{-4, 33}, std::pair<int, int>{-8, 1},
        std::pair<int, int>{-12, 22}}) {
    builder.CreateStore(llvm::ConstantInt::get(i32, value), stackPointer(delta));
  }
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenFunction =
      module.getFunction("i386_native_frame_float_vararg");
  if (!expect(rewrittenFunction != nullptr,
              "i386 native frame float vararg caller missing")) {
    return false;
  }
  llvm::CallInst *rewritten = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(rewrittenFunction)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == "__fprintf_chk") {
      rewritten = call;
    }
  }
  if (!expect(rewritten != nullptr,
              "i386 native frame float vararg call missing")) {
    return false;
  }
  auto constantArg = [&](unsigned index) -> llvm::ConstantInt * {
    return rewritten->arg_size() <= index
               ? nullptr
               : llvm::dyn_cast<llvm::ConstantInt>(
                     rewritten->getArgOperand(index));
  };
  llvm::ConstantInt *arg0 = constantArg(0);
  llvm::ConstantInt *arg1 = constantArg(1);
  llvm::ConstantInt *arg2 = constantArg(2);
  llvm::ConstantFP *arg3 =
      rewritten->arg_size() <= 3
          ? nullptr
          : llvm::dyn_cast<llvm::ConstantFP>(rewritten->getArgOperand(3));
  bool doubleOk = arg3 != nullptr &&
                  arg3->getValueAPF().convertToDouble() == 3.14;
  return expect(rewritten->arg_size() >= 4,
                "i386 native frame float vararg tail was not bound") &&
         expect(arg0 != nullptr && arg0->getZExtValue() == 22,
                "i386 native frame float vararg first stack arg was not bound") &&
         expect(arg1 != nullptr && arg1->getZExtValue() == 1,
                "i386 native frame float vararg second stack arg was not bound") &&
         expect(arg2 != nullptr && arg2->getZExtValue() == 33,
                "i386 native frame float vararg third stack arg was not bound") &&
         expect(doubleOk,
                "i386 native frame float vararg double was not bound") &&
         expect(summary.CallArgStoresMarked == 4,
                "i386 native frame float vararg stores were not marked") &&
         verifyOk(module,
                  "module failed verifier after native frame float vararg rewrite");
}

bool testI386StackPointerSummaryOutgoingVarArgPrefixIsBound() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-esp-summary-vararg-prefix", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  (void)createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *calleeType = llvm::FunctionType::get(i32, {}, true);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "i386_esp_summary_vararg", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateBr(callBlock);

  builder.SetInsertPoint(callBlock);
  llvm::PHINode *esp = builder.CreatePHI(i32, 1, "ESP.range_summary_ssa.test");
  esp->addIncoming(llvm::ConstantInt::get(i32, 0x1000), entry);
  esp->setMetadata("notdec.register.summary_ssa.phi",
                   summaryPhiMetadata(context, "ESP"));
  for (auto [delta, value] :
       {std::pair<int, int>{-4, 33}, std::pair<int, int>{-8, 1},
        std::pair<int, int>{-12, 22}}) {
    llvm::Value *argAddress = builder.CreateAdd(
        esp, llvm::ConstantInt::get(i32, delta), "esp.summary.arg.addr");
    llvm::Value *argPointer =
        builder.CreateIntToPtr(argAddress, llvm::PointerType::get(context, 0));
    builder.CreateStore(llvm::ConstantInt::get(i32, value), argPointer);
  }
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenFunction =
      module.getFunction("i386_esp_summary_vararg");
  if (!expect(rewrittenFunction != nullptr,
              "i386 ESP summary vararg caller missing")) {
    return false;
  }
  llvm::CallInst *rewritten = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(rewrittenFunction)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == "__fprintf_chk") {
      rewritten = call;
    }
  }
  auto constantArg = [&](unsigned index) -> llvm::ConstantInt * {
    return rewritten == nullptr || rewritten->arg_size() <= index
               ? nullptr
               : llvm::dyn_cast<llvm::ConstantInt>(
                     rewritten->getArgOperand(index));
  };
  llvm::ConstantInt *arg0 = constantArg(0);
  llvm::ConstantInt *arg1 = constantArg(1);
  llvm::ConstantInt *arg2 = constantArg(2);
  return expect(rewritten != nullptr, "i386 ESP summary vararg call missing") &&
         expect(rewritten->arg_size() >= 3,
                "i386 ESP summary vararg prefix was not rewritten") &&
         expect(arg0 != nullptr && arg0->getZExtValue() == 22,
                "i386 ESP summary first stack arg was not bound") &&
         expect(arg1 != nullptr && arg1->getZExtValue() == 1,
                "i386 ESP summary second stack arg was not bound") &&
         expect(arg2 != nullptr && arg2->getZExtValue() == 33,
                "i386 ESP summary third stack arg was not bound") &&
         expect(summary.CallArgStoresMarked == 3,
                "i386 ESP summary vararg stores were not marked") &&
         verifyOk(module,
                  "module failed verifier after ESP summary vararg rewrite");
}

bool testKnownVarArgExternalInfersDefinedAbiInputs() {
  struct KnownVarArgCase {
    const char *Name;
    unsigned FixedArgs;
    unsigned ExpectedCallArgs = 6;
  };
  const KnownVarArgCase cases[] = {
      {"__isoc23_sscanf", 2}, {"__isoc99_sscanf", 2}, {"__asprintf_chk", 3},
      {"__snprintf_chk", 5},  {"__syslog_chk", 2},    {"fscanf", 2},
      {"prctl", 1, 3},
  };

  for (const KnownVarArgCase &testCase : cases) {
    llvm::LLVMContext context;
    llvm::Module module(
        std::string("summary-ssa-known-vararg-") + testCase.Name, context);
    attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
    llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
    llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");

    auto *calleeType =
        llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
    llvm::Function *callee = llvm::Function::Create(
        calleeType, llvm::GlobalValue::ExternalLinkage, testCase.Name, module);
    auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *function = llvm::Function::Create(
        type, llvm::GlobalValue::ExternalLinkage,
        std::string("known_vararg_call_") + testCase.Name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                  "RDI");
    storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                  "RSI");
    storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 3),
                  "RDX");
    storeRegister(builder, rcx, llvm::ConstantInt::get(rcx->getValueType(), 4),
                  "RCX");
    storeRegister(builder, r8, llvm::ConstantInt::get(r8->getValueType(), 5),
                  "R8");
    storeRegister(builder, r9, llvm::ConstantInt::get(r9->getValueType(), 6),
                  "R9");
    builder.CreateCall(calleeType, callee);
    builder.CreateRetVoid();

    auto summary = notdec::bin2llvm::runNativeRegisterElimination(module);
    llvm::CallInst *call = nullptr;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst)) {
        if (candidate->getCalledFunction() != nullptr &&
            candidate->getCalledFunction()->getName() == testCase.Name) {
          call = candidate;
        }
      }
    }

    bool calleeIsVarArg = false;
    if (call != nullptr && call->getCalledFunction() != nullptr) {
      llvm::FunctionType *rewrittenType =
          call->getCalledFunction()->getFunctionType();
      calleeIsVarArg = rewrittenType->isVarArg() &&
                       rewrittenType->getNumParams() == testCase.FixedArgs;
    }

    if (!expect(call != nullptr, "known vararg external call missing") ||
        !expect(call->arg_size() == testCase.ExpectedCallArgs,
                "known vararg external dropped ABI varargs") ||
        !expect(calleeIsVarArg,
                "known vararg external did not keep vararg function type") ||
        !expect(summary.DeadStoresRemoved == 6,
                "dead ABI stores before vararg external were not removed") ||
        !expect(!moduleHasInstructionMetadata(
                    module, "notdec.vararg_tail_inputs"),
                "legacy vararg external left !notdec.vararg_tail_inputs") ||
        !verifyOk(module,
                  "module failed verifier after vararg external rewrite")) {
      return false;
    }
  }
  return true;
}

bool testKnownVarArgFixedOnlyCallDoesNotReadTail() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-known-vararg-fixed-only", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "R9");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "vararg_fixed_only_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 3),
                "RDX");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenCaller =
      module.getFunction("vararg_fixed_only_caller");
  llvm::CallInst *rewrittenCall = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__fprintf_chk") {
        rewrittenCall = candidate;
      }
    }
  }

  return expect(rewrittenCaller != nullptr,
                "known vararg fixed-only caller missing") &&
         expect(
             rewrittenCaller->arg_empty(),
             "known vararg fixed-only call leaked a tail register argument") &&
         expect(rewrittenCall != nullptr,
                "known vararg fixed-only call missing") &&
         expect(rewrittenCall->arg_size() == 3,
                "known vararg fixed-only call used wrong arity") &&
         verifyOk(module,
                  "module failed verifier after fixed-only vararg rewrite");
}

bool testKnownVarArgCallsitesKeepIndependentArities() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-known-vararg-callsite-arities", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "vararg_two_calls", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 3),
                "RDX");
  builder.CreateCall(calleeType, callee);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 4),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 5),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 6),
                "RDX");
  storeRegister(builder, rcx, llvm::ConstantInt::get(rcx->getValueType(), 7),
                "RCX");
  storeRegister(builder, r8, llvm::ConstantInt::get(r8->getValueType(), 8),
                "R8");
  storeRegister(builder, r9, llvm::ConstantInt::get(r9->getValueType(), 9),
                "R9");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenCaller = module.getFunction("vararg_two_calls");
  std::vector<unsigned> arities;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName() == "__fprintf_chk") {
        arities.push_back(call->arg_size());
      }
    }
  }

  return expect(arities.size() == 2,
                "known vararg callsite test lost a call") &&
         expect(arities[0] == 3,
                "known vararg fixed-only callsite used wrong arity") &&
         expect(arities[1] == 6,
                "known vararg extended callsite used wrong arity") &&
         verifyOk(module,
                  "module failed verifier after per-callsite vararg rewrite");
}

bool testKnownVarArgDoesNotReuseStaleCallerSavedTail() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-known-vararg-stale-tail", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "vararg_stale_tail", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 3),
                "RDX");
  storeRegister(builder, rcx, llvm::ConstantInt::get(rcx->getValueType(), 4),
                "RCX");
  storeRegister(builder, r8, llvm::ConstantInt::get(r8->getValueType(), 5),
                "R8");
  builder.CreateCall(calleeType, callee);

  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 6),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 7),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 8),
                "RDX");
  storeRegister(builder, rcx, llvm::ConstantInt::get(rcx->getValueType(), 9),
                "RCX");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenCaller = module.getFunction("vararg_stale_tail");
  std::vector<unsigned> arities;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName() == "__fprintf_chk") {
        arities.push_back(call->arg_size());
      }
    }
  }

  return expect(arities.size() == 2, "stale-tail test lost a call") &&
         expect(arities[0] == 5, "first vararg call used wrong arity") &&
         expect(arities[1] == 4,
                "second vararg call reused stale R8 as an argument") &&
         verifyOk(module, "module failed verifier after stale-tail rewrite");
}

bool testKnownVarArgUsesSseCountForFloatTail() {
  // %al 只数向量寄存器个数：纯浮点尾巴（ZMM0 写 + RAX=1、无 RCX/R8 写）
  // 应得 3 固定 + 1 浮点 = 4 参；同一调用点还显式写了 RCX/R8 时，整型
  // 尾巴必须同时计数（T2 起不再因 %al != 0 跳过整型变参），得 6 参。
  auto runCase = [](bool writeIntegerTail, unsigned expectedArity,
                    const char *label) {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-known-vararg-float-tail", context);
    attachTestIntegerAndFloatVarArgAbi(module);
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
    llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
    llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::Type *zmmType = llvm::IntegerType::get(context, 512);
    llvm::GlobalVariable *zmm0 =
        createRegisterGlobal(module, "ZMM0", zmmType, 4608, 64);

    auto *calleeType =
        llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
    llvm::Function *callee = llvm::Function::Create(
        calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk",
        module);
    auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *function =
        llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                               "vararg_float_tail_caller", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                  "RDI");
    storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                  "RSI");
    storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 3),
                  "RDX");
    if (writeIntegerTail) {
      storeRegister(builder, rcx,
                    llvm::ConstantInt::get(rcx->getValueType(), 0), "RCX");
      storeRegister(builder, r8,
                    llvm::ConstantInt::get(r8->getValueType(), 0), "R8");
    }
    storeRegister(builder, rax, llvm::ConstantInt::get(rax->getValueType(), 1),
                  "RAX");
    llvm::StoreInst *zmmStore = storeRegister(
        builder, zmm0,
        llvm::ConstantInt::get(zmmType,
                               llvm::APInt(512, 0x3ff0000000000000ULL)),
        "ZMM0");
    // 真实 lifted IR 会给 SSE 浮点写打 notdec.register.float_write 标记；
    // 只有带这个标记的 XMM 槽才算浮点参数证据（movq/punpcklqdq 整数打包不算）。
    zmmStore->setMetadata(
        "notdec.register.float_write",
        llvm::MDNode::get(context, llvm::MDString::get(context, "1")));
    builder.CreateCall(calleeType, callee);
    builder.CreateRetVoid();

    notdec::bin2llvm::runNativeRegisterElimination(module);
    llvm::Function *rewrittenCaller =
        module.getFunction("vararg_float_tail_caller");
    llvm::CallInst *rewrittenCall = nullptr;
    if (rewrittenCaller != nullptr) {
      for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
        auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
            candidate->getCalledFunction()->getName() == "__fprintf_chk") {
          rewrittenCall = candidate;
        }
      }
    }

    bool ok = expect(rewrittenCall != nullptr,
                     "known vararg float call missing") &&
              expect(rewrittenCall != nullptr &&
                         rewrittenCall->arg_size() == expectedArity,
                     label) &&
              expect(rewrittenCall != nullptr &&
                         rewrittenCall->arg_size() >= 4 &&
                         rewrittenCall->getArgOperand(3)->getType()->isDoubleTy(),
                     "known vararg float tail was not rewritten to double");
    if (writeIntegerTail && rewrittenCall != nullptr &&
        rewrittenCall->arg_size() == 6) {
      // 混合尾巴的整型参（RCX/R8 的显式 0 写）排在浮点参之后，仍是 i64 0。
      for (unsigned index = 4; index < 6; ++index) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(rewrittenCall->getArgOperand(index));
        ok &= expect(constant != nullptr && constant->isZero(),
                     "known vararg integer tail after float was not kept");
      }
    }
    return ok &&
           verifyOk(module,
                    "module failed verifier after known vararg float rewrite");
  };

  return runCase(false, 4,
                 "pure float vararg tail used wrong arity (expected 4)") &&
         runCase(true, 6,
                 "mixed float+integer vararg tail used wrong arity "
                 "(expected 6)");
}

// O2/expr::gmp_die (FUN_2360) 真实形态端到端：mov %rdi,%rcx 后
// call __fprintf_chk(...) 再 abort。局部 SSA 已生成
// call_in(@RCX, %RDI.entry)，接口重写必须把 %RDI.entry 提升为形参并把
// 它作为第 4 个变参传给 __fprintf_chk，不得只传 3 个固定参数。
bool testKnownVarArgCrossRegisterEntryCopyReachesTailE2E() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-gmp-die-e2e", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *calleeType = llvm::FunctionType::get(i64, {});
  llvm::Function *fprintfChk = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *abortFn = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}),
      llvm::GlobalValue::ExternalLinkage, "abort", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "gmp_die_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryRdi = loadRegister(builder, rdi, "RDI", "rdi.entry");
  storeRegister(builder, rcx, entryRdi, "RCX");
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 7), "RDI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(i64, 97970), "RDX");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64, 1), "RSI");
  storeRegister(builder, rax, llvm::ConstantInt::get(i64, 0), "RAX");
  builder.CreateCall(calleeType, fprintfChk);
  builder.CreateCall(abortFn->getFunctionType(), abortFn);
  builder.CreateUnreachable();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  // 形参必须由 Phase 2 在 Phase 3 之前就已确定，不依赖 Phase 3 事后改 shape。
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto *functionDemand = functionFacts(demand, "gmp_die_like");
  const auto *rdiDemand =
      functionDemand != nullptr ? registerFacts(*functionDemand, "RDI")
                                : nullptr;
  const auto *shape = functionShape(demand, "gmp_die_like");
  bool phase2Ok =
      expect(rdiDemand != nullptr && !rdiDemand->EntryDemanded.isZero(),
             "phase 2 did not demand gmp_die_like RDI entry parameter") &&
      expect(shape != nullptr && shape->ParamWidths.count("RDI") != 0,
             "phase 2 shape is missing gmp_die_like RDI parameter");
  if (!phase2Ok) {
    if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    return false;
  }
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *rewritten = module.getFunction("gmp_die_like");
  llvm::CallInst *call = nullptr;
  llvm::Argument *rdiParam = nullptr;
  if (rewritten != nullptr) {
    for (llvm::Argument &arg : rewritten->args()) {
      if (arg.getName().contains("RDI")) {
        rdiParam = &arg;
      }
    }
    for (llvm::Instruction &inst : llvm::instructions(rewritten)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__fprintf_chk") {
        call = candidate;
      }
    }
  }
  return expect(rewritten != nullptr && rdiParam != nullptr,
                "gmp_die_like lost its RDI entry parameter") &&
         expect(call != nullptr && call->arg_size() == 4,
                "gmp_die_like __fprintf_chk call dropped the RCX vararg") &&
         expect(call != nullptr && call->arg_size() == 4 &&
                    call->getArgOperand(3) == rdiParam,
                "gmp_die_like RCX vararg is not the RDI entry parameter") &&
         verifyOk(module, "module failed verifier after gmp_die_like rewrite");
}

// 跨函数端到端：caller（入口 %R8）→ callee（%RDI、%R9）→ @error 变参。
// callee 把入口 %R9 搬进 %RCX 作为 error 的第 4 个变参。Phase 2 必须在
// Phase 3 之前就把 R9 提升为 callee 形参，并沿 call_in(@R9, entry @R8)
// 反传成 caller 的 R8 形参；Phase 3 的调用点必须按 ABI 顺序把 caller 的
// R8 实参传给 callee 的 R9（不是补常量 0，也不能落到 stack+8 之后）。
bool testCrossFunctionVarArgEntryCopyForwardsCallerRegisterE2E() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-cross-function-entry-copy-e2e", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "cross_function_vararg_e2e_sink");

  llvm::Function *error = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::ExternalLinkage, "error", module);
  auto *calleeType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage,
      "cross_function_vararg_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "fmt"), sink);
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64, 1), "RSI");
    storeRegister(builder, rdx, llvm::ConstantInt::get(i64, 0), "RDX");
    // callee 显式把入口 %R9 搬进 %RCX 作为 @error 的第 4 个变参。
    storeRegister(builder, rcx,
                  loadRegister(builder, r9, "R9", "r9.entry"), "RCX");
    builder.CreateCall(error->getFunctionType(), error);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage,
      "cross_function_vararg_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    // caller 把自己的入口 %R8 搬进 %R9 传给 callee 的第 2 个形参。
    storeRegister(builder, r9,
                  loadRegister(builder, r8, "R8", "r8.entry"), "R9");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  // Phase 2 单独取一次事实：形参必须在 Phase 3 之前就已确定。
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  bool phase2Ok = true;
  const auto *calleeDemand =
      functionFacts(demand, "cross_function_vararg_callee");
  const auto *callerDemand =
      functionFacts(demand, "cross_function_vararg_caller");
  phase2Ok &=
      expect(calleeDemand != nullptr &&
                 registerFacts(*calleeDemand, "R9") != nullptr &&
                 !registerFacts(*calleeDemand, "R9")->EntryDemanded.isZero(),
             "phase 2 did not demand the callee R9 entry parameter");
  phase2Ok &=
      expect(callerDemand != nullptr &&
                 registerFacts(*callerDemand, "R8") != nullptr &&
                 !registerFacts(*callerDemand, "R8")->EntryDemanded.isZero(),
             "phase 2 did not propagate the callee R9 demand to caller R8");
  const auto *calleeShape =
      functionShape(demand, "cross_function_vararg_callee");
  const auto *callerShape =
      functionShape(demand, "cross_function_vararg_caller");
  phase2Ok &=
      expect(calleeShape != nullptr &&
                 calleeShape->ParamWidths.count("R9") != 0,
             "phase 2 shape is missing the callee R9 parameter");
  phase2Ok &=
      expect(callerShape != nullptr &&
                 callerShape->ParamWidths.count("R8") != 0,
             "phase 2 shape is missing the caller R8 parameter");
  if (!phase2Ok) {
    if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    return false;
  }

  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *rewrittenCallee =
      module.getFunction("cross_function_vararg_callee");
  llvm::Function *rewrittenCaller =
      module.getFunction("cross_function_vararg_caller");
  llvm::Argument *calleeR9Param = nullptr;
  unsigned calleeR9Index = 0;
  llvm::Argument *callerR8Param = nullptr;
  llvm::CallInst *calleeCall = nullptr;
  if (rewrittenCallee != nullptr) {
    unsigned index = 0;
    for (llvm::Argument &arg : rewrittenCallee->args()) {
      if (arg.getName().contains("R9")) {
        calleeR9Param = &arg;
        calleeR9Index = index;
      }
      ++index;
    }
  }
  if (rewrittenCaller != nullptr) {
    for (llvm::Argument &arg : rewrittenCaller->args()) {
      if (arg.getName().contains("R8")) {
        callerR8Param = &arg;
      }
    }
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() ==
              "cross_function_vararg_callee") {
        calleeCall = candidate;
      }
    }
  }
  return expect(rewrittenCallee != nullptr && calleeR9Param != nullptr,
                "callee lost its R9 entry parameter") &&
         expect(rewrittenCaller != nullptr && callerR8Param != nullptr,
                "caller lost its R8 entry parameter") &&
         expect(calleeCall != nullptr && calleeCall->arg_size() == 2,
                "caller passed the wrong number of arguments to callee") &&
         expect(calleeCall != nullptr && calleeCall->arg_size() > calleeR9Index &&
                    calleeCall->getArgOperand(calleeR9Index) == callerR8Param,
                "caller did not forward its R8 parameter as the callee R9 "
                "argument") &&
         verifyOk(module,
                  "module failed verifier after cross-function vararg rewrite");
}

// 多层 caller 双向传播：grandcaller（入口 %RDI）→ caller（%RDI、%R8）→
// callee（%RDI、%R9）→ @error 变参。grandcaller 把入口 %RDI 搬进 %R8，
// caller 再把入口 %R8 搬进 %R9，callee 把入口 %R9 搬进 %RCX 作为 error 的
// 第 4 个变参。Phase 2 必须把 callee R9 的需求沿两层调用点一路反传成
// caller 的 R8 与 grandcaller 的 RDI，不依赖 Phase 3 事后追加形参。
bool testMultiLevelCrossFunctionVarArgEntryCopyForwardsCallerRegisterE2E() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-multi-level-cross-function-entry-copy-e2e",
                      context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_level_vararg_e2e_sink");

  llvm::Function *error = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::ExternalLinkage, "error", module);
  auto *calleeType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage,
      "multi_level_vararg_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "fmt"), sink);
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64, 1), "RSI");
    storeRegister(builder, rdx, llvm::ConstantInt::get(i64, 0), "RDX");
    storeRegister(builder, rcx,
                  loadRegister(builder, r9, "R9", "r9.entry"), "RCX");
    builder.CreateCall(error->getFunctionType(), error);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage,
      "multi_level_vararg_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, r9,
                  loadRegister(builder, r8, "R8", "r8.entry"), "R9");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  llvm::Function *grandcaller = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage,
      "multi_level_vararg_grandcaller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", grandcaller));
    storeRegister(builder, r8,
                  loadRegister(builder, rdi, "RDI", "rdi.entry"), "R8");
    builder.CreateCall(caller);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  bool phase2Ok = true;
  const auto *calleeDemand =
      functionFacts(demand, "multi_level_vararg_callee");
  const auto *callerDemand =
      functionFacts(demand, "multi_level_vararg_caller");
  const auto *grandcallerDemand =
      functionFacts(demand, "multi_level_vararg_grandcaller");
  phase2Ok &=
      expect(calleeDemand != nullptr &&
                 registerFacts(*calleeDemand, "R9") != nullptr &&
                 !registerFacts(*calleeDemand, "R9")->EntryDemanded.isZero(),
             "phase 2 did not demand the multi-level callee R9 entry "
             "parameter");
  phase2Ok &=
      expect(callerDemand != nullptr &&
                 registerFacts(*callerDemand, "R8") != nullptr &&
                 !registerFacts(*callerDemand, "R8")->EntryDemanded.isZero(),
             "phase 2 did not propagate the callee R9 demand to the middle "
             "caller R8");
  phase2Ok &=
      expect(grandcallerDemand != nullptr &&
                 registerFacts(*grandcallerDemand, "RDI") != nullptr &&
                 !registerFacts(*grandcallerDemand, "RDI")
                      ->EntryDemanded.isZero(),
             "phase 2 did not propagate the demand to the grandcaller RDI");
  const auto *calleeShape =
      functionShape(demand, "multi_level_vararg_callee");
  const auto *callerShape =
      functionShape(demand, "multi_level_vararg_caller");
  const auto *grandcallerShape =
      functionShape(demand, "multi_level_vararg_grandcaller");
  phase2Ok &= expect(calleeShape != nullptr &&
                         calleeShape->ParamWidths.count("R9") != 0,
                     "phase 2 shape is missing the multi-level callee R9 "
                     "parameter");
  phase2Ok &= expect(callerShape != nullptr &&
                         callerShape->ParamWidths.count("R8") != 0,
                     "phase 2 shape is missing the multi-level caller R8 "
                     "parameter");
  phase2Ok &= expect(grandcallerShape != nullptr &&
                         grandcallerShape->ParamWidths.count("RDI") != 0,
                     "phase 2 shape is missing the multi-level grandcaller RDI "
                     "parameter");
  phase2Ok &= expect(demand.MissingEntryChannelBits == 0,
                     "multi-level vararg demand left missing entry channel "
                     "bits");
  if (!phase2Ok) {
    if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    return false;
  }

  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *rewrittenCallee =
      module.getFunction("multi_level_vararg_callee");
  llvm::Function *rewrittenCaller =
      module.getFunction("multi_level_vararg_caller");
  llvm::Function *rewrittenGrandcaller =
      module.getFunction("multi_level_vararg_grandcaller");
  llvm::Argument *calleeR9Param = nullptr;
  unsigned calleeR9Index = 0;
  if (rewrittenCallee != nullptr) {
    unsigned index = 0;
    for (llvm::Argument &arg : rewrittenCallee->args()) {
      if (arg.getName().contains("R9")) {
        calleeR9Param = &arg;
        calleeR9Index = index;
      }
      ++index;
    }
  }
  llvm::Argument *callerR8Param = nullptr;
  unsigned callerR8Index = 0;
  llvm::CallInst *callerCalleeCall = nullptr;
  llvm::CallInst *calleeErrorCall = nullptr;
  if (rewrittenCaller != nullptr) {
    unsigned index = 0;
    for (llvm::Argument &arg : rewrittenCaller->args()) {
      if (arg.getName().contains("R8")) {
        callerR8Param = &arg;
        callerR8Index = index;
      }
      ++index;
    }
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate == nullptr || candidate->getCalledFunction() == nullptr) {
        continue;
      }
      if (candidate->getCalledFunction()->getName() ==
          "multi_level_vararg_callee") {
        callerCalleeCall = candidate;
      }
    }
  }
  if (rewrittenCallee != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCallee)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "error") {
        calleeErrorCall = candidate;
      }
    }
  }
  llvm::Argument *grandcallerRdiParam = nullptr;
  llvm::CallInst *grandcallerCallerCall = nullptr;
  if (rewrittenGrandcaller != nullptr) {
    for (llvm::Argument &arg : rewrittenGrandcaller->args()) {
      if (arg.getName().contains("RDI")) {
        grandcallerRdiParam = &arg;
      }
    }
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenGrandcaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() ==
              "multi_level_vararg_caller") {
        grandcallerCallerCall = candidate;
      }
    }
  }
  return expect(rewrittenCallee != nullptr && calleeR9Param != nullptr,
                "multi-level callee lost its R9 entry parameter") &&
         expect(rewrittenCaller != nullptr && callerR8Param != nullptr,
                "multi-level caller lost its R8 entry parameter") &&
         expect(rewrittenGrandcaller != nullptr &&
                    grandcallerRdiParam != nullptr,
                "multi-level grandcaller lost its RDI entry parameter") &&
         expect(calleeErrorCall != nullptr &&
                    calleeErrorCall->arg_size() == 4 &&
                    calleeErrorCall->getArgOperand(3) == calleeR9Param,
                "multi-level callee did not pass its R9 parameter to the "
                "error vararg") &&
         expect(callerCalleeCall != nullptr &&
                    callerCalleeCall->arg_size() == 2 &&
                    callerCalleeCall->arg_size() > calleeR9Index &&
                    callerCalleeCall->getArgOperand(calleeR9Index) ==
                        callerR8Param,
                "multi-level caller did not forward its R8 parameter as the "
                "callee R9 argument") &&
         expect(grandcallerCallerCall != nullptr &&
                    grandcallerCallerCall->arg_size() == 2 &&
                    grandcallerCallerCall->arg_size() > callerR8Index &&
                    grandcallerCallerCall->getArgOperand(callerR8Index) ==
                        grandcallerRdiParam,
                "multi-level grandcaller did not forward its RDI parameter as "
                "the caller R8 argument") &&
         verifyOk(module,
                  "module failed verifier after multi-level vararg rewrite");
}

// O0/b2sum::rpl_fcntl_DUPFD (FUN_ee60) 真实形态端到端：
// mov %esi,-8(%rbp); mov -8(%rbp),%edx; xor %esi,%esi; call fcntl。
// 局部 SSA 已生成 call_in(@RDX, 0, %RSI.entry_part)（低 32 位）与
// 高 32 位 0，接口重写必须保留 %RSI.arg 形参并给 fcntl 第 3 参传
// zext(%RSI.arg)，不得折成 i64 0。
bool testKnownVarArgNarrowFrameCopyReachesFcntlE2E() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-fcntl-dupfd-e2e", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *calleeType = llvm::FunctionType::get(i64, {});
  llvm::Function *fcntl = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "fcntl", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "rpl_fcntl_dupfd_like",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(module, i64, i32,
                                                              64, 32);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(module, i64, i32,
                                                               64, 32);
  // 与真实 FUN_ee60 相同的 notdec_stack.native 帧槽布局（offset 12 存 EDI、
  // offset 8 存 ESI），保证 spill/reload 转发走的是真实形态。
  llvm::AllocaInst *stack = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 24), nullptr,
      "notdec_stack.native");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  builder.CreateCall(keep, {stack});
  llvm::Value *slotRdi = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), stack,
      llvm::ConstantInt::get(i64, 12), "slot.rdi");
  llvm::Value *slotRsi = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), stack,
      llvm::ConstantInt::get(i64, 8), "slot.rsi");
  llvm::Value *edi = builder.CreateCall(
      partialRead, {rdi, llvm::ConstantInt::get(i64, 0)}, "edi.entry");
  builder.CreateStore(edi, slotRdi);
  llvm::Value *esi = builder.CreateCall(
      partialRead, {rsi, llvm::ConstantInt::get(i64, 0)}, "esi.entry");
  builder.CreateStore(esi, slotRsi);
  llvm::Value *loadedRdi = builder.CreateLoad(i32, slotRdi, "slot.rdi.load");
  builder.CreateCall(partialWrite,
                     {rdi, loadedRdi, llvm::ConstantInt::get(i64, 0)});
  builder.CreateCall(partialWrite,
                     {rdi, llvm::ConstantInt::get(i32, 0),
                      llvm::ConstantInt::get(i64, 32)});
  llvm::Value *loadedRsi = builder.CreateLoad(i32, slotRsi, "slot.rsi.load");
  builder.CreateCall(partialWrite,
                     {rdx, loadedRsi, llvm::ConstantInt::get(i64, 0)});
  builder.CreateCall(partialWrite,
                     {rdx, llvm::ConstantInt::get(i32, 0),
                      llvm::ConstantInt::get(i64, 32)});
  builder.CreateCall(partialWrite,
                     {rsi, llvm::ConstantInt::get(i32, 0),
                      llvm::ConstantInt::get(i64, 0)});
  storeRegister(builder, rax, llvm::ConstantInt::get(i64, 0), "RAX");
  builder.CreateCall(calleeType, fcntl);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *rewritten = module.getFunction("rpl_fcntl_dupfd_like");
  llvm::CallInst *call = nullptr;
  llvm::Argument *rsiParam = nullptr;
  bool hasRdiParam = false;
  if (rewritten != nullptr) {
    for (llvm::Argument &arg : rewritten->args()) {
      if (arg.getName().contains("RSI")) {
        rsiParam = &arg;
      }
      if (arg.getName().contains("RDI")) {
        hasRdiParam = true;
      }
    }
    for (llvm::Instruction &inst : llvm::instructions(rewritten)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "fcntl") {
        call = candidate;
      }
    }
  }
  llvm::Value *thirdArg =
      call != nullptr && call->arg_size() == 3 ? call->getArgOperand(2)
                                               : nullptr;
  llvm::Value *thirdSource = thirdArg;
  if (auto *zext = llvm::dyn_cast_or_null<llvm::ZExtInst>(thirdArg)) {
    thirdSource = zext->getOperand(0);
  }
  return expect(rewritten != nullptr && hasRdiParam && rsiParam != nullptr,
                "rpl_fcntl_dupfd_like lost its RSI entry parameter") &&
         expect(call != nullptr && call->arg_size() == 3,
                "rpl_fcntl_dupfd_like fcntl call dropped the vararg") &&
         expect(thirdArg != nullptr && !llvm::isa<llvm::Constant>(thirdArg),
                "rpl_fcntl_dupfd_like fcntl third arg folded to a constant") &&
         expect(rsiParam != nullptr && thirdSource == rsiParam,
                "rpl_fcntl_dupfd_like fcntl third arg is not zext(%RSI.arg)") &&
         verifyOk(module,
                  "module failed verifier after rpl_fcntl_dupfd_like rewrite");
}

// 中段入口位经跨寄存器拷贝进外部 vararg 尾槽：低 8 位本地写入后完整读取
// %RDI（其余位仍为入口值）并搬进 %RCX 作为 __fprintf_chk 的第 4 个变参。
// Phase 1 结构效应 MayUseEntry 只覆盖 bits 8..63（raw 不含 bit 0），Phase 2
// 仍必须把源入口按自然 ABI 宽度从 bit 0 包络成 RDI 形参并反传，不得退化成
// 寄存器读或依赖 Phase 3 补形参。
bool testKnownVarArgMidRegisterEntryCopyReachesTailE2E() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-mid-register-entry-copy-e2e", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *calleeType = llvm::FunctionType::get(i64, {});
  llvm::Function *fprintfChk = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "mid_register_vararg_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(module, i64, i8,
                                                              64, 8);
  builder.CreateCall(partialWrite,
                     {rdi, llvm::ConstantInt::get(i8, 0),
                      llvm::ConstantInt::get(i64, 0)});
  llvm::LoadInst *rdiValue = loadRegister(builder, rdi, "RDI", "rdi.mid");
  storeRegister(builder, rcx, rdiValue, "RCX");
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 7), "RDI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(i64, 97970), "RDX");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64, 1), "RSI");
  storeRegister(builder, rax, llvm::ConstantInt::get(i64, 0), "RAX");
  builder.CreateCall(calleeType, fprintfChk);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto *functionDemand =
      functionFacts(demand, "mid_register_vararg_caller");
  const auto *rdiDemand = functionDemand != nullptr
                              ? registerFacts(*functionDemand, "RDI")
                              : nullptr;
  const auto *shape = functionShape(demand, "mid_register_vararg_caller");
  bool phase2Ok =
      expect(rdiDemand != nullptr && !rdiDemand->EntryDemanded.isZero(),
             "phase 2 did not demand the mid-register source RDI entry") &&
      expect(shape != nullptr && shape->ParamWidths.count("RDI") != 0,
             "phase 2 shape is missing the mid-register source RDI "
             "parameter") &&
      expect(demand.MissingEntryChannelBits == 0,
             "mid-register vararg demand left missing entry channel bits");
  if (!phase2Ok) {
    if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    return false;
  }

  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *rewritten = module.getFunction("mid_register_vararg_caller");
  llvm::CallInst *call = nullptr;
  llvm::Argument *rdiParam = nullptr;
  if (rewritten != nullptr) {
    for (llvm::Argument &arg : rewritten->args()) {
      if (arg.getName().contains("RDI")) {
        rdiParam = &arg;
      }
    }
    for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__fprintf_chk") {
        call = candidate;
      }
    }
  }
  llvm::Value *tailArg =
      call != nullptr && call->arg_size() == 4 ? call->getArgOperand(3)
                                               : nullptr;
  return expect(rewritten != nullptr && rdiParam != nullptr,
                "mid_register_vararg_caller lost its RDI entry parameter") &&
         expect(call != nullptr && call->arg_size() == 4,
                "mid_register_vararg_caller __fprintf_chk call dropped the RCX "
                "vararg") &&
         expect(tailArg != nullptr &&
                    valueDependsOnArgument(tailArg, rdiParam),
                "mid_register_vararg_caller RCX vararg is not derived from the "
                "RDI entry parameter") &&
         verifyOk(module,
                  "module failed verifier after mid-register vararg rewrite");
}

// clang22/Os/stat out_string/out_uint 真实形态端到端：入口 RDX 先存进
// callee-saved RBX，调用内部 helper（clobber RDX）后从 RBX 恢复到 RDX，
// 再作为 __printf_chk 的第 3 个（vararg）实参。Phase 1 已按调用点证据
// 接受该尾巴并挂 !notdec.vararg_forwarded_entry；Phase 2 必须把入口 RDX
// 拉进形参，Phase 3 必须把 RDX.arg 传给 __printf_chk，且最终 IR 不残留
// 临时 metadata。
bool testKnownVarArgForwardedEntryArgTailE2E() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-forwarded-entry-arg-e2e", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *sinkRdi = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "forwarded_entry_arg_sink_rdi");
  auto *sinkRsi = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "forwarded_entry_arg_sink_rsi");

  auto *calleeType = llvm::FunctionType::get(i64, {});
  llvm::Function *printfChk = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__printf_chk", module);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  // Internal helper like stat FUN_62ee: clobbers caller-saved RDX, preserves
  // callee-saved RBX.
  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "make_format_like", module);
  {
    llvm::IRBuilder<> b(
        llvm::BasicBlock::Create(context, "entry", helper));
    storeRegister(b, rdx, llvm::ConstantInt::get(i64, 0x1234), "RDX");
    b.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "out_string_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  // Observe entry RDI/RSI so the final signature retains RDI/RSI/RDX (RDX is
  // the 3rd formal parameter, matching out_string/out_uint).
  builder.CreateStore(loadRegister(builder, rdi, "RDI", "rdi.entry"), sinkRdi);
  builder.CreateStore(loadRegister(builder, rsi, "RSI", "rsi.entry"), sinkRsi);
  llvm::Value *rdxEntry = loadRegister(builder, rdx, "RDX", "rdx.entry");
  storeRegister(builder, rbx, rdxEntry, "RBX");
  builder.CreateCall(helper);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 1), "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64, 2), "RSI");
  llvm::Value *restored = loadRegister(builder, rbx, "RBX", "rbx.reload");
  storeRegister(builder, rdx, restored, "RDX");
  builder.CreateCall(calleeType, printfChk);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto *functionDemand = functionFacts(demand, "out_string_like");
  const auto *rdxDemand = functionDemand != nullptr
                              ? registerFacts(*functionDemand, "RDX")
                              : nullptr;
  const auto *shape = functionShape(demand, "out_string_like");
  bool phase2Ok =
      expect(rdxDemand != nullptr && !rdxDemand->EntryDemanded.isZero(),
             "phase 2 did not demand out_string_like RDX entry parameter") &&
      expect(shape != nullptr && shape->ParamWidths.count("RDX") != 0,
             "phase 2 shape is missing out_string_like RDX parameter");
  if (!phase2Ok) {
    if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    return false;
  }

  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_VARARG_E2E") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  llvm::Function *rewritten = module.getFunction("out_string_like");
  llvm::Argument *rdxParam = nullptr;
  unsigned rdxParamIndex = 0;
  llvm::CallInst *call = nullptr;
  if (rewritten != nullptr) {
    unsigned index = 0;
    for (llvm::Argument &arg : rewritten->args()) {
      if (arg.getName().contains("RDX")) {
        rdxParam = &arg;
        rdxParamIndex = index;
      }
      ++index;
    }
    for (llvm::Instruction &inst : llvm::instructions(rewritten)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__printf_chk") {
        call = candidate;
      }
    }
  }
  bool metadataRemains = false;
  for (llvm::Function &f : module) {
    for (llvm::Instruction &inst : llvm::instructions(f)) {
      if (inst.getMetadata("notdec.vararg_forwarded_entry") != nullptr ||
          inst.getMetadata("notdec.vararg_tail_inputs") != nullptr) {
        metadataRemains = true;
      }
    }
  }
  return expect(rewritten != nullptr && rdxParam != nullptr,
                "out_string_like lost its RDX entry parameter") &&
         expect(rdxParamIndex == 2 && rewritten != nullptr &&
                    rewritten->arg_size() == 3,
                "out_string_like did not keep RDX as the 3rd parameter") &&
         expect(call != nullptr && call->arg_size() == 3 &&
                    call->getArgOperand(2) == rdxParam,
                "out_string_like did not forward RDX.arg as the 3rd "
                "__printf_chk argument") &&
         expect(!hasRegisterLoad(*rewritten, "RDX"),
                "out_string_like kept an RDX register read") &&
         expect(!metadataRemains,
                "vararg forwarded-entry temporary metadata remained in "
                "final IR") &&
         verifyOk(module,
                  "module failed verifier after forwarded-entry vararg test");
}

// 负例：open(path, 0) 不触碰入口 RDX，Phase 1 不得把 RDX 收进 vararg 尾巴
// 或挂转发标记，最终仍只有 2 个固定实参，不拖出 RDX 形参/寄存器读。
bool testKnownVarArgUntouchedEntryTailStaysTwoArgsE2E() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-untouched-entry-open-e2e", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *open = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "open", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "open_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 0x1000), "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64, 0), "RSI");
  // RDX intentionally untouched (no load/store/partial access).
  builder.CreateCall(open);
  builder.CreateRetVoid();

  // 三阶段路径：局部 SSA 阶段挂临时 vararg 尾巴 metadata 供 Phase 2/3
  // 使用，接口重写后必须全部清除；未触碰入口 RDX 仍不得变成第 3 参。
  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *rewrittenOpen = module.getFunction("open");
  llvm::Function *rewrittenCaller = module.getFunction("open_caller");
  llvm::CallInst *openCall = nullptr;
  bool metadataRemains = false;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "open") {
        openCall = candidate;
      }
    }
  }
  for (llvm::Function &f : module) {
    for (llvm::Instruction &inst : llvm::instructions(f)) {
      if (inst.getMetadata("notdec.vararg_forwarded_entry") != nullptr ||
          inst.getMetadata("notdec.vararg_tail_inputs") != nullptr) {
        metadataRemains = true;
      }
    }
  }
  bool hasRdxParam = false;
  if (rewrittenCaller != nullptr) {
    for (llvm::Argument &arg : rewrittenCaller->args()) {
      if (arg.getName().contains("RDX")) {
        hasRdxParam = true;
      }
    }
  }
  return expect(rewrittenOpen != nullptr && rewrittenOpen->isVarArg() &&
                    rewrittenOpen->getFunctionType()->getNumParams() == 2,
                "open did not stay vararg with 2 fixed parameters") &&
         expect(openCall != nullptr && openCall->arg_size() == 2,
                "open(path, 0) grew a third vararg from untouched RDX") &&
         expect(rewrittenCaller != nullptr && !hasRdxParam &&
                    rewrittenCaller->arg_size() == 0,
                "open_caller fabricated an RDX entry parameter") &&
         expect(!hasRegisterLoad(*rewrittenCaller, "RDX") &&
                    !hasRegisterStore(*rewrittenCaller, "RDX"),
                "open_caller left an untouched RDX register access") &&
         expect(!metadataRemains,
                "open vararg rewrite left temporary metadata in final IR") &&
         verifyOk(module,
                  "module failed verifier after untouched-entry open test");
}

bool testKnownVarArgZeroTailKeepsConstantZero() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-known-vararg-zero-tail-constant", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "vararg_zero_tail_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 3),
                "RDX");
  storeRegister(builder, rcx, llvm::ConstantInt::get(rcx->getValueType(), 0),
                "RCX");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterElimination(module);
  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);
  llvm::Function *rewrittenCaller =
      module.getFunction("vararg_zero_tail_caller");
  llvm::CallInst *rewrittenCall = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__fprintf_chk") {
        rewrittenCall = candidate;
      }
    }
  }
  return expect(rewrittenCall != nullptr, "known vararg zero call missing") &&
         expect(rewrittenCall->arg_size() == 4,
                "known vararg zero call used wrong arity") &&
         expect(
             llvm::isa<llvm::ConstantInt>(rewrittenCall->getArgOperand(3)) &&
                 llvm::cast<llvm::ConstantInt>(rewrittenCall->getArgOperand(3))
                     ->isZero(),
             "known vararg zero tail was not kept as constant zero") &&
         expect(cleanup.VarArgUnknownHelpersLowered == 0,
                "constant zero vararg used an unknown helper") &&
         verifyOk(module,
                  "module failed verifier after known vararg zero rewrite");
}

// 变参尾巴的值依赖占位（freeze(poison) 经 phi/insert 混进来）时，默认落成
// 调用点寄存器读（%RCX.vararg_read），而不是 vararg_unknown → poison：
// poison 进实参会把调用点变成 UB，寄存器读保留寄存器/位段/位置。
// （UnprovenVarArgBareRead=false 时回落到旧的 vararg_unknown→poison 路径。）
bool testKnownVarArgUnknownPhiTailUsesBareRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-known-vararg-unknown-phi-tail-poison",
                      context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "vararg_unknown_phi_tail_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *unknownBlock =
      llvm::BasicBlock::Create(context, "unknown", function);
  llvm::BasicBlock *zeroBlock =
      llvm::BasicBlock::Create(context, "zero", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 3),
                "RDX");
  llvm::Value *cond = builder.CreateFreeze(
      llvm::PoisonValue::get(llvm::Type::getInt1Ty(context)), "unknown_cond");
  builder.CreateCondBr(cond, unknownBlock, zeroBlock);

  builder.SetInsertPoint(unknownBlock);
  auto *tail32Type = llvm::Type::getInt32Ty(context);
  llvm::Value *unknown =
      builder.CreateFreeze(llvm::PoisonValue::get(tail32Type), "tail_unknown");
  builder.CreateBr(merge);

  builder.SetInsertPoint(zeroBlock);
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *tail = builder.CreatePHI(tail32Type, 2, "tail");
  tail->addIncoming(unknown, unknownBlock);
  tail->addIncoming(llvm::ConstantInt::get(tail32Type, 0), zeroBlock);
  llvm::Function *insert =
      notdec::bin2llvm::getOrInsertNativeRegisterValueInsert(
          module, rcx->getValueType(), tail32Type, 64, 32);
  llvm::Value *tail64 = builder.CreateCall(
      insert,
      {llvm::ConstantInt::get(rcx->getValueType(), 0), tail,
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "tail_insert");
  storeRegister(builder, rcx, tail64, "RCX");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterElimination(module);
  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);
  llvm::Function *rewrittenCaller =
      module.getFunction("vararg_unknown_phi_tail_caller");
  llvm::CallInst *rewrittenCall = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__fprintf_chk") {
        rewrittenCall = candidate;
      }
    }
  }

  bool bareReadTail = false;
  if (rewrittenCall != nullptr && rewrittenCall->arg_size() == 4) {
    llvm::Value *tail = rewrittenCall->getArgOperand(3);
    auto *load = llvm::dyn_cast<llvm::LoadInst>(tail);
    bareReadTail =
        load != nullptr &&
        load->getPointerOperand()->stripPointerCasts() == rcx &&
        load->getMetadata("notdec.register.summary_ssa.vararg_read") != nullptr;
  }

  return expect(rewrittenCall != nullptr,
                "known vararg unknown-phi call missing") &&
         expect(rewrittenCall->arg_size() == 4,
                "known vararg unknown-phi call used wrong arity") &&
         expect(bareReadTail,
                "known vararg unknown-phi tail was not rewritten to a bare read") &&
         expect(!llvm::isa<llvm::PoisonValue>(rewrittenCall->getArgOperand(3)),
                "vararg tail argument must not be poison") &&
         expect(cleanup.VarArgUnknownHelpersLowered == 0,
                "bare-read path still produced a vararg_unknown helper") &&
         verifyOk(module,
                  "module failed verifier after unknown-phi vararg rewrite");
}

bool testNonX64VarArgUnknownPhiTailDoesNotUsePoisonHelper() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-non-x64-vararg-unknown-tail", context);
  attachTestAbiWithInputs(module, {"A0", "A1", "A2", "A3"});
  llvm::GlobalVariable *a0 = createRegisterGlobal(module, "A0");
  llvm::GlobalVariable *a1 = createRegisterGlobal(module, "A1");
  llvm::GlobalVariable *a2 = createRegisterGlobal(module, "A2");
  llvm::GlobalVariable *a3 = createRegisterGlobal(module, "A3");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "non_x64_vararg_unknown_tail_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *unknownBlock =
      llvm::BasicBlock::Create(context, "unknown", function);
  llvm::BasicBlock *zeroBlock =
      llvm::BasicBlock::Create(context, "zero", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, a0, llvm::ConstantInt::get(a0->getValueType(), 1),
                "A0");
  storeRegister(builder, a1, llvm::ConstantInt::get(a1->getValueType(), 2),
                "A1");
  storeRegister(builder, a2, llvm::ConstantInt::get(a2->getValueType(), 3),
                "A2");
  llvm::Value *cond = builder.CreateFreeze(
      llvm::PoisonValue::get(llvm::Type::getInt1Ty(context)), "unknown_cond");
  builder.CreateCondBr(cond, unknownBlock, zeroBlock);

  builder.SetInsertPoint(unknownBlock);
  auto *tail32Type = llvm::Type::getInt32Ty(context);
  llvm::Value *unknown =
      builder.CreateFreeze(llvm::PoisonValue::get(tail32Type), "tail_unknown");
  builder.CreateBr(merge);

  builder.SetInsertPoint(zeroBlock);
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *tail = builder.CreatePHI(tail32Type, 2, "tail");
  tail->addIncoming(unknown, unknownBlock);
  tail->addIncoming(llvm::ConstantInt::get(tail32Type, 0), zeroBlock);
  llvm::Function *insert =
      notdec::bin2llvm::getOrInsertNativeRegisterValueInsert(
          module, a3->getValueType(), tail32Type, 64, 32);
  llvm::Value *tail64 = builder.CreateCall(
      insert,
      {llvm::ConstantInt::get(a3->getValueType(), 0), tail,
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "tail_insert");
  storeRegister(builder, a3, tail64, "A3");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterElimination(module);
  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);
  llvm::Function *rewrittenCaller =
      module.getFunction("non_x64_vararg_unknown_tail_caller");
  llvm::CallInst *rewrittenCall = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__fprintf_chk") {
        rewrittenCall = candidate;
      }
    }
  }

  return expect(rewrittenCall != nullptr,
                "non-x64 vararg unknown call missing") &&
         expect(rewrittenCall->arg_size() == 4,
                "non-x64 vararg unknown call used wrong arity") &&
         expect(cleanup.VarArgUnknownHelpersLowered == 0,
                "non-x64 vararg used an x64-only unknown helper") &&
         expect(!moduleHasFunctionNamed(module,
                                        "notdec.register.vararg_unknown.i64"),
                "non-x64 vararg unknown helper declaration remained") &&
         verifyOk(module,
                  "module failed verifier after non-x64 vararg rewrite");
}

bool testUnknownExternalArityUsesVarArgTail() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-unknown-external-max-arity", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});

  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "unknown_external_arity", module);
  // 条件用函数参数：常量真分支会被后面的 SimplifyCFG 折掉，长调用点就看不到了。
  auto *callerType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt1Ty(context)}, false);
  llvm::Function *function =
      llvm::Function::Create(callerType, llvm::GlobalValue::ExternalLinkage,
                             "unknown_external_arity_callers", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *shortCall =
      llvm::BasicBlock::Create(context, "short_call", function);
  llvm::BasicBlock *longCall =
      llvm::BasicBlock::Create(context, "long_call", function);
  llvm::BasicBlock *done = llvm::BasicBlock::Create(context, "done", function);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(function->getArg(0), shortCall, longCall);

  builder.SetInsertPoint(shortCall);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  builder.CreateCall(calleeType, callee);
  builder.CreateBr(done);

  builder.SetInsertPoint(longCall);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 2),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 3),
                "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(rdx->getValueType(), 4),
                "RDX");
  builder.CreateCall(calleeType, callee);
  builder.CreateBr(done);

  builder.SetInsertPoint(done);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("unknown_external_arity");
  bool hasInconsistentArityWarning = false;
  for (const notdec::bin2llvm::NativeRegisterEliminationWarning &warning :
       summary.Warnings) {
    hasInconsistentArityWarning |=
        warning.CalleeName == "unknown_external_arity" &&
        warning.Reason == "inconsistent_unknown_external_arity";
  }

  llvm::Function *rewrittenCaller =
      module.getFunction("unknown_external_arity_callers");
  std::vector<unsigned> callArities;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == rewritten) {
        callArities.push_back(call->arg_size());
      }
    }
  }
  std::sort(callArities.begin(), callArities.end());
  bool hasVarArgWarning = false;
  for (const notdec::bin2llvm::NativeRegisterEliminationWarning &warning :
       summary.Warnings) {
    hasVarArgWarning |= warning.CalleeName == "unknown_external_arity" &&
                        warning.Reason == "inferred_unknown_external_vararg";
  }
  std::string arityMessage =
      "unknown external call sites did not keep their own arity (got";
  for (unsigned arity : callArities) {
    arityMessage += " " + std::to_string(arity);
  }
  arityMessage += ")";

  return expect(rewritten != nullptr,
                "unknown external arity callee missing") &&
         expect(rewritten->isVarArg(),
                "inconsistent unknown external arity was not modeled as "
                "vararg") &&
         expect(rewritten->arg_size() == 1,
                "unknown external fixed prefix did not use the min arity") &&
         expect(callArities == std::vector<unsigned>({1, 3}),
                arityMessage.c_str()) &&
         expect(hasInconsistentArityWarning,
                "unknown external arity mismatch warning missing") &&
         expect(hasVarArgWarning,
                "unknown external vararg inference warning missing") &&
         verifyOk(module,
                  "module failed verifier after unknown external arity test");
}

bool testVarArgPrologueWithTwoInitsInDifferentBlocksIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-two-inits", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_two_inits", builder);
  llvm::Value *vaList =
      emitManualVaListInit(builder, fixture.Frame, 0, 8, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  emitManualVaListInit(builder, fixture.Frame, 0, 8, 208);
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  return expect(summary.FunctionsDetected == 1,
                "two-init vararg prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "two-init vararg prologue was not rewritten") &&
         expect(summary.VaStartCallsInserted == 2,
                "two-init prologue did not insert two llvm.va_start") &&
         expect(countVaStartCalls(*fixture.Function) == 2,
                "two-init prologue did not keep two llvm.va_start") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 0,
                "hand-written va_list fields survived the rewrite") &&
         expect(summary.VaListFieldStoresRemoved == 6,
                "two-init prologue did not remove both field store groups") &&
         expect(info.has_value() && info->FixedGp == 1,
                "two-init prologue did not recover fixed_gp");
}

bool testVarArgPrologueWithTwoInitsInOneBlockIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-one-block", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_one_block", builder);
  llvm::Value *vaList =
      emitManualVaListInit(builder, fixture.Frame, 0, 8, 208);
  builder.CreateCall(fixture.UseVaList, {vaList});
  emitManualVaListInit(builder, fixture.Frame, 0, 8, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  // 第二个 va_start 必须插在第一次调用之后：否则中间那次重新初始化被挪到了
  // 调用前面，语义就错了。
  int firstVaStart = -1;
  int lastVaStart = -1;
  int firstUse = -1;
  int index = 0;
  for (llvm::Instruction &inst : fixture.Function->getEntryBlock()) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName().starts_with("llvm.va_start")) {
        if (firstVaStart < 0) {
          firstVaStart = index;
        }
        lastVaStart = index;
      }
      if (call->getCalledFunction() == fixture.UseVaList && firstUse < 0) {
        firstUse = index;
      }
    }
    ++index;
  }
  return expect(summary.FunctionsDetected == 1,
                "same-block two-init prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "same-block two-init prologue was not rewritten") &&
         expect(countVaStartCalls(*fixture.Function) == 2,
                "same-block two-init prologue did not keep two va_start") &&
         expect(firstVaStart >= 0 && firstVaStart < firstUse &&
                    firstUse < lastVaStart,
                "second va_start was not placed after the first use") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 0,
                "hand-written va_list fields survived the rewrite");
}

bool testVarArgPrologueWithTwoVaListObjectsIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-two-objects", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_two_objects", builder);
  llvm::Value *first = emitManualVaListInit(builder, fixture.Frame, 0, 8, 208);
  llvm::Value *second =
      emitManualVaListInit(builder, fixture.Frame, 64, 8, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateCall(fixture.UseVaList, {first});
  builder.CreateCall(fixture.UseVaList, {second});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::set<llvm::Value *> startPointers;
  for (llvm::Instruction &inst : llvm::instructions(*fixture.Function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName().starts_with("llvm.va_start")) {
      startPointers.insert(call->getArgOperand(0));
    }
  }
  return expect(summary.FunctionsDetected == 1,
                "two-va_list prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "two-va_list prologue was not rewritten") &&
         expect(summary.VaStartCallsInserted == 2,
                "two-va_list prologue did not insert two llvm.va_start") &&
         expect(startPointers.size() == 2 && startPointers.count(first) == 1 &&
                    startPointers.count(second) == 1,
                "two-va_list prologue did not use each va_list pointer") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 0 &&
                    countManualVaListConstantStores(*fixture.Function, 64) == 0,
                "hand-written va_list fields survived the rewrite");
}

bool testVarArgPrologueWithConflictingInitsIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-conflict", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_conflict", builder);
  llvm::Value *first = emitManualVaListInit(builder, fixture.Frame, 0, 8, 208);
  emitManualVaListInit(builder, fixture.Frame, 64, 16, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateCall(fixture.UseVaList, {first});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "conflicting va_list inits were detected") &&
         expect(summary.FunctionsRewritten == 0,
                "conflicting va_list inits were rewritten") &&
         expect(countVaStartCalls(*fixture.Function) == 0,
                "conflicting va_list inits inserted llvm.va_start") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 2 &&
                    countManualVaListConstantStores(*fixture.Function, 64) == 2,
                "conflicting va_list inits were partially rewritten");
}

// va_arg 的 gp_offset 推进会以常量 store（如 store i32 24）出现在后续基本块，
// 它和入口块的 fp_offset=48 不是同一个 va_start 的初始化对。旧实现把跨块的两
// 条 store 配对，得到 fixed_gp=3 后与本块 gp_offset=16 的 fixed_gp=2 冲突，
// 于是整函数被跳过（rpl_fcntl 类函数）。
bool testVarArgPrologueAllowsFoldedGpAdvanceInSeparateBlock() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-folded-gp-advance", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture = buildVarArgTestFixture(
      module, "vararg_folded_gp_advance", builder);
  // entry：手写 SysV va_list 初始化 {gp_offset=16, fp_offset=48}。
  llvm::Value *vaList =
      emitManualVaListInit(builder, fixture.Frame, 0, 16, 208);
  // AL 守卫把后续指令放进 done 块：这里的 store i32 24 是 va_arg 推进
  // gp_offset 的常量折叠，不是第二个 va_start。
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 24),
      emitFramePointer(builder, fixture.Frame, 0));
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  // 只允许删掉入口块的初始化字段；后续块里的折叠推进必须保留。
  bool foldedAdvanceRemains =
      countManualVaListConstantStores(*fixture.Function, 0) == 1;
  bool detectedAndRewritten =
      expect(summary.FunctionsDetected == 1,
             "separate-block folded gp advance was not detected") &&
      expect(summary.FunctionsRewritten == 1,
             "separate-block folded gp advance was not rewritten") &&
      expect(info.has_value() && info->FixedGp == 2,
             "separate-block folded gp advance recovered a wrong fixed_gp") &&
      expect(summary.VaStartCallsInserted == 1 &&
                 countVaStartCalls(*fixture.Function) == 1,
             "separate-block folded gp advance did not insert llvm.va_start") &&
      expect(foldedAdvanceRemains,
             "separate-block va_arg gp_offset advance was removed");
  if (!detectedAndRewritten) {
    return false;
  }

  // 此刻函数签名还不是变参，llvm.va_start 会被 verifier 拒绝；走完整 SSA
  // 让签名带上 ...，再复用 verifyOk。
  notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *finalFunction =
      module.getFunction("vararg_folded_gp_advance");
  return expect(finalFunction != nullptr,
                "vararg function lost after folded gp advance SSA") &&
         expect(finalFunction->isVarArg(),
                "folded gp advance function signature is not variadic") &&
         verifyOk(module,
                  "module failed verifier after folded gp advance SSA");
}

// 同一个基本块里同一 gp_offset 槽先写 16、再写 24（模拟 va_arg 常量折叠没有
// 分块的情况）仍然是两个不同的初始化常量，必须继续保守拒绝，不能因为放宽了
// 跨块配对就接受。
bool testVarArgPrologueWithFoldedGpAdvanceInSameBlockIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-same-block-folded-gp", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_same_block_folded_gp", builder);
  llvm::Value *vaList =
      emitManualVaListInit(builder, fixture.Frame, 0, 16, 208);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 24),
      emitFramePointer(builder, fixture.Frame, 0));
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "same-block conflicting gp_offset init was detected") &&
         expect(summary.FunctionsRewritten == 0,
                "same-block conflicting gp_offset init was rewritten") &&
         expect(summary.VaStartCallsInserted == 0 &&
                    countVaStartCalls(*fixture.Function) == 0,
                "same-block conflicting gp_offset init inserted llvm.va_start") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function),
                "same-block conflicting gp_offset init attached metadata") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 3,
                "same-block conflicting gp_offset init was partially rewritten");
}

bool testVarArgPrologueWithNoGpSavesIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-no-gp", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture = buildVarArgTestFixture(
      module, "vararg_no_gp", builder, /*withGpSaves=*/false);
  llvm::Value *vaList =
      emitManualVaListInit(builder, fixture.Frame, 0, 48, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  return expect(summary.FunctionsDetected == 1,
                "no-GP-save vararg prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "no-GP-save vararg prologue was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 6,
                "no-GP-save case did not recover fixed_gp=6") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*fixture.Function) == 1,
                "no-GP-save case did not insert one llvm.va_start") &&
         expect(summary.RegisterSavesRemoved == 2,
                "no-GP-save case did not remove the XMM saves") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 0,
                "hand-written va_list fields survived the rewrite");
}

// Clang 22 -O2 把 gp_offset/fp_offset 合并成一条 i64 常量 store
// （movabs $0x3000000010 形态）：低 32 位 gp_offset，高 32 位 fp_offset=48。
llvm::Value *emitPackedVaListInit(llvm::IRBuilder<> &builder,
                                  llvm::AllocaInst *frame,
                                  uint64_t vaListOffset,
                                  uint64_t gpOffsetValue,
                                  uint64_t saveAreaOffset,
                                  uint64_t fpOffsetValue = 48) {
  llvm::LLVMContext &context = builder.getContext();
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Value *vaList = emitFramePointer(builder, frame, vaListOffset);
  builder.CreateStore(
      builder.CreatePtrToInt(
          emitFramePointer(builder, frame, saveAreaOffset), i64Type),
      emitFramePointer(builder, frame, vaListOffset + 16));
  builder.CreateStore(
      builder.CreatePtrToInt(
          emitFramePointer(builder, frame, saveAreaOffset + 176), i64Type),
      emitFramePointer(builder, frame, vaListOffset + 8));
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type,
                             (fpOffsetValue << 32) | gpOffsetValue),
      vaList);
  return vaList;
}

// 类型 A（O2/chcon rpl_fcntl 形态）：2 个固定 GP 参数，保存 RDX..R9 到
// base+16..，test %al 后保存 ZMM0/ZMM1，join 块里用打包 i64 store 初始化
// va_list（gp_offset=16, fp_offset=48）。
bool testVarArgProloguePackedGpFpWithGpAndXmmSavesIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-packed-gp-xmm", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_packed_gp_xmm", builder);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  builder.CreateStore(loadRegister(builder, rdx, "RDX", "saved_rdx"),
                      emitFramePointer(builder, fixture.Frame, 224));
  builder.CreateStore(loadRegister(builder, rcx, "RCX", "saved_rcx"),
                      emitFramePointer(builder, fixture.Frame, 232));
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  llvm::Value *vaList =
      emitPackedVaListInit(builder, fixture.Frame, 0, 16, 208);
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  return expect(summary.FunctionsDetected == 1,
                "packed gp/fp prologue with GP+XMM saves was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "packed gp/fp prologue with GP+XMM saves was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 2 &&
                    info->SaveAreaOffset == 208,
                "packed gp/fp case recovered a wrong fixed_gp/save_area") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*fixture.Function) == 1,
                "packed gp/fp case did not insert one llvm.va_start") &&
         expect(summary.RegisterSavesRemoved == 6,
                "packed gp/fp case did not remove GP+XMM saves") &&
         expect(summary.VaListFieldStoresRemoved == 3,
                "packed gp/fp case did not remove the packed field stores") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 0,
                "packed va_list fields survived the rewrite");
}

// 类型 B（O2/hostid parse_gnu_standard_options_only 形态）：6 个固定 GP
// 参数、无 GP 保存，仅 AL 守卫的 XMM 保存区，打包 i64 = gp_offset=48。
bool testVarArgProloguePackedGpFpWithNoGpSavesIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-packed-no-gp", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture = buildVarArgTestFixture(
      module, "vararg_packed_no_gp", builder, /*withGpSaves=*/false);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  llvm::Value *vaList =
      emitPackedVaListInit(builder, fixture.Frame, 0, 48, 208);
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  return expect(summary.FunctionsDetected == 1,
                "packed gp/fp prologue with no GP saves was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "packed gp/fp prologue with no GP saves was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 6 &&
                    info->SaveAreaOffset == 208,
                "packed no-GP case did not recover fixed_gp=6") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*fixture.Function) == 1,
                "packed no-GP case did not insert one llvm.va_start") &&
         expect(summary.RegisterSavesRemoved == 2,
                "packed no-GP case did not remove the XMM saves") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 0,
                "packed no-GP va_list fields survived the rewrite");
}

// 反例：打包 i64 高 32 位不是 fp_offset=48 时不是 SysV va_start 形态，
// 必须整体放弃（不能只看低 32 位的 gp_offset）。
bool testVarArgProloguePackedGpFpWithWrongFpOffsetIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-packed-bad-fp", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_packed_bad_fp", builder);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  llvm::Value *vaList = emitPackedVaListInit(
      builder, fixture.Frame, 0, 16, 208, /*fpOffsetValue=*/40);
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "packed store with wrong fp_offset was detected") &&
         expect(summary.FunctionsRewritten == 0,
                "packed store with wrong fp_offset was rewritten") &&
         expect(countVaStartCalls(*fixture.Function) == 0,
                "packed store with wrong fp_offset inserted llvm.va_start") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function),
                "packed store with wrong fp_offset attached metadata") &&
         expect(countManualVaListConstantStores(*fixture.Function, 0) == 1,
                "packed store with wrong fp_offset was partially rewritten");
}

// 反例：同一 va_list 槽同块混用打包 i64 与分离 i32 对两种 gp_offset 写法，
// 不是单一 va_start 序列，必须整体放弃。
bool testVarArgPrologueMixedPackedAndI32InitIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-packed-mixed", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture =
      buildVarArgTestFixture(module, "vararg_packed_mixed", builder);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  llvm::Value *vaList =
      emitPackedVaListInit(builder, fixture.Frame, 0, 16, 208);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 16),
                      emitFramePointer(builder, fixture.Frame, 0));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 48),
                      emitFramePointer(builder, fixture.Frame, 4));
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "mixed packed/i32 va_list init was detected") &&
         expect(summary.FunctionsRewritten == 0,
                "mixed packed/i32 va_list init was rewritten") &&
         expect(countVaStartCalls(*fixture.Function) == 0,
                "mixed packed/i32 va_list init inserted llvm.va_start") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function),
                "mixed packed/i32 va_list init attached metadata");
}

bool testVarArgPrologueWithSpillAndAlNoiseIsDetected() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-spill", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *i512Type = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", i512Type, 0, 64);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "spill_sink");
  llvm::Function *useVaList = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false),
      llvm::GlobalValue::ExternalLinkage, "spill_use_va_list", module);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "native_vararg_wrapper_spill", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *xmmSave =
      llvm::BasicBlock::Create(context, "xmm_save", function);
  llvm::BasicBlock *done = llvm::BasicBlock::Create(context, "done", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  auto framePointer = [&](uint64_t offset) {
    return builder.CreateGEP(llvm::Type::getInt8Ty(context), frame,
                             llvm::ConstantInt::get(i64Type, offset));
  };
  llvm::Value *fixed = loadRegister(builder, rdi, "RDI", "fixed");
  builder.CreateStore(fixed, sink);
  // 真保存区：R8/R9 落在 base=208 的 +32/+40。
  llvm::Value *savedR8 = loadRegister(builder, r8, "R8", "saved_r8");
  builder.CreateStore(savedR8, framePointer(240));
  llvm::Value *savedR9 = loadRegister(builder, r9, "R9", "saved_r9");
  builder.CreateStore(savedR9, framePointer(248));
  // 普通 spill：同一个 R8 再存到别的帧槽（base=160 ≠ 208），旧逻辑会因此放弃。
  // 槽位要避开 FP 保存区窗口（fpBase=256 起 128 字节）和 va_list 窗口（0..24）。
  llvm::Value *spilledR8 = loadRegister(builder, r8, "R8", "spilled_r8");
  builder.CreateStore(spilledR8, framePointer(192));
  // 无关的 AL 用途：把 AL 当数据存到内存（格式解析里的常见形态），旧逻辑的 AL
  // 闭包会因"非标志用途"整函数放弃。
  llvm::Value *unrelatedAl = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0),
          llvm::Type::getInt8Ty(context), 64, 8),
      {rax, llvm::ConstantInt::get(i64Type, 0)}, "unrelated_al");
  builder.CreateStore(unrelatedAl, sink);
  // 手写 va_list（+0 gp_offset、+4 fp_offset、+8 overflow、+16 reg_save_area）。
  llvm::GlobalVariable *overflow = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "spill_overflow_area");
  llvm::Value *overflowValue = loadRegister(builder, overflow, "overflow");
  builder.CreateStore(llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 8),
                      framePointer(0));
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 48),
      framePointer(4));
  builder.CreateStore(overflowValue, framePointer(8));
  builder.CreateStore(
      builder.CreatePtrToInt(framePointer(208), i64Type), framePointer(16));
  llvm::Value *al = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0),
          llvm::Type::getInt8Ty(context), 64, 8),
      {rax, llvm::ConstantInt::get(i64Type, 0)}, "al");
  llvm::Value *alZero = builder.CreateICmpEQ(
      al, llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0));
  builder.CreateCondBr(alZero, done, xmmSave);
  builder.SetInsertPoint(xmmSave);
  llvm::Value *savedZmm = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128Type, 512, 128),
      {zmm0, llvm::ConstantInt::get(i64Type, 0)}, "saved_zmm0");
  builder.CreateStore(savedZmm, framePointer(256));
  builder.CreateBr(done);
  builder.SetInsertPoint(done);
  builder.CreateCall(useVaList, {framePointer(0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteOptions options;
  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module, options);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  unsigned vaStarts = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName().starts_with("llvm.va_start")) {
      ++vaStarts;
    }
  }
  return expect(summary.FunctionsDetected == 1,
                "vararg prologue with an ordinary spill was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "vararg prologue with an ordinary spill was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 1,
                "spill case did not recover fixed_gp") &&
         expect(vaStarts == 1, "spill case did not insert llvm.va_start");
}

bool testVarArgPrologueWithSingleGpSaveIsDetected() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-single-gp", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *i512Type = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", i512Type, 0, 64);
  llvm::GlobalVariable *zmm1 =
      createRegisterGlobal(module, "ZMM1", i512Type, 0, 64);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "single_gp_sink");
  llvm::Function *useVaList = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false),
      llvm::GlobalValue::ExternalLinkage, "single_gp_use_va_list", module);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(
          llvm::Type::getVoidTy(context),
          {i64Type, i64Type, i64Type, i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "native_vararg_single_gp", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *xmmSave =
      llvm::BasicBlock::Create(context, "xmm_save", function);
  llvm::BasicBlock *done = llvm::BasicBlock::Create(context, "done", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  auto framePointer = [&](uint64_t offset) {
    return builder.CreateGEP(llvm::Type::getInt8Ty(context), frame,
                             llvm::ConstantInt::get(i64Type, offset));
  };
  // 5 个固定参数：RDI..R8 在入口被读。
  for (llvm::GlobalVariable *reg : {rdi, rsi, rdx, rcx, r8}) {
    builder.CreateStore(
        loadRegister(builder, reg, reg->getName().str(), "fixed"), sink);
  }
  // 保存区 base=208：变参从 R9 开始，所以只有 +40 一个槽。
  llvm::Value *savedR9 = loadRegister(builder, r9, "R9", "saved_r9");
  builder.CreateStore(savedR9, framePointer(248));
  // 手写 va_list：gp_offset=40（5 个固定 GP 参数）、fp_offset=48。
  llvm::GlobalVariable *overflow = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "single_gp_overflow_area");
  llvm::Value *overflowValue = loadRegister(builder, overflow, "overflow");
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 40), framePointer(0));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 48), framePointer(4));
  builder.CreateStore(overflowValue, framePointer(8));
  builder.CreateStore(
      builder.CreatePtrToInt(framePointer(208), i64Type), framePointer(16));
  llvm::Value *al = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0),
          llvm::Type::getInt8Ty(context), 64, 8),
      {rax, llvm::ConstantInt::get(i64Type, 0)}, "al");
  llvm::Value *alZero = builder.CreateICmpEQ(
      al, llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0));
  builder.CreateCondBr(alZero, done, xmmSave);
  builder.SetInsertPoint(xmmSave);
  llvm::Value *savedZmm0 = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128Type, 512, 128),
      {zmm0, llvm::ConstantInt::get(i64Type, 0)}, "saved_zmm0");
  builder.CreateStore(savedZmm0, framePointer(256));
  llvm::Value *savedZmm1 = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128Type, 512, 128),
      {zmm1, llvm::ConstantInt::get(i64Type, 0)}, "saved_zmm1");
  builder.CreateStore(savedZmm1, framePointer(272));
  builder.CreateBr(done);
  builder.SetInsertPoint(done);
  builder.CreateCall(useVaList, {framePointer(0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteOptions options;
  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module, options);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  unsigned vaStarts = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName().starts_with("llvm.va_start")) {
      ++vaStarts;
    }
  }
  return expect(summary.FunctionsDetected == 1,
                "single GP save vararg prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "single GP save vararg prologue was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 5,
                "single GP save case did not recover fixed_gp=5") &&
         expect(vaStarts == 1,
                "single GP save case did not insert llvm.va_start");
}

bool testVarArgPrologueIgnoresCrossBlockGpOffsetBump() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-cross-block-gp-bump", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture = buildVarArgTestFixture(
      module, "vararg_cross_block_gp_bump", builder);
  llvm::Value *vaList = emitManualVaListInit(builder, fixture.Frame, 0, 16, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  // 后续块里常量折叠出来的 va_arg 推进写：不能被 va_start 块里的
  // fp_offset=48 跨块配对，否则会误算成 fixed_gp=3。
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 24),
      emitFramePointer(builder, fixture.Frame, 0));
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  return expect(summary.FunctionsDetected == 1,
                "cross-block gp_offset bump prevented detection") &&
         expect(summary.FunctionsRewritten == 1,
                "cross-block gp_offset bump prevented rewrite") &&
         expect(info.has_value() && info->FixedGp == 2,
                "cross-block gp_offset bump corrupted fixed_gp") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*fixture.Function) == 1,
                "cross-block gp_offset bump case did not insert one va_start");
}

bool testVarArgProloguePrefersCandidateMatchingXmmSaveArea() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-xmm-save-area", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture = buildVarArgTestFixture(
      module, "vararg_xmm_save_area", builder);
  // 两个大小同为 2 的 GP 组：真保存区 base=208（R8/R9 -> 240/248），
  // 另一个 base=96 的普通 spill 组（同样 R8/R9 -> 128/136）。旧实现按
  // base 升序选中 96，随后 FP 窗口撞上 240/248 整函数放弃。
  llvm::GlobalVariable *r8 = module.getGlobalVariable("R8");
  llvm::GlobalVariable *r9 = module.getGlobalVariable("R9");
  if (!expect(r8 != nullptr && r9 != nullptr, "R8/R9 globals missing")) {
    return false;
  }
  builder.CreateStore(loadRegister(builder, r8, "R8", "spill_r8"),
                      emitFramePointer(builder, fixture.Frame, 128));
  builder.CreateStore(loadRegister(builder, r9, "R9", "spill_r9"),
                      emitFramePointer(builder, fixture.Frame, 136));
  llvm::Value *vaList = emitManualVaListInit(builder, fixture.Frame, 0, 8, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  return expect(summary.FunctionsDetected == 1,
                "XMM-aligned save-area candidate was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "XMM-aligned save-area candidate was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 1 &&
                    info->SaveAreaOffset == 208,
                "wrong GP save-area candidate was selected") &&
         expect(countVaStartCalls(*fixture.Function) == 1,
                "XMM-aligned save-area case did not insert va_start");
}

bool testVarArgPrologueNoGpSavesWithUnrelatedSpillsAndXmmStores() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-unrelated-spills", context);
  llvm::IRBuilder<> builder(context);
  VarArgTestFixture fixture = buildVarArgTestFixture(
      module, "vararg_unrelated_spills", builder, /*withGpSaves=*/false);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *i512Type = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *r8 = module.getGlobalVariable("R8");
  if (!expect(r8 != nullptr, "R8 global missing")) {
    return false;
  }
  // 无关 GP spill：R8 -> base=32 的单槽组（fixed_gp=6 时不是变参保存区）。
  builder.CreateStore(loadRegister(builder, r8, "R8", "unrelated_gp_spill"),
                      emitFramePointer(builder, fixture.Frame, 64));
  // 无关 128-bit ZMM 栈写：base=48 的单槽 XMM 组，必须被跳过，不能和真正的
  // XMM 保存区 base=208 混为一谈。
  llvm::GlobalVariable *zmm2 =
      createRegisterGlobal(module, "ZMM2", i512Type, 0, 64);
  llvm::Value *unrelatedZmm = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128Type, 512, 128),
      {zmm2, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "unrelated_zmm");
  builder.CreateStore(unrelatedZmm,
                      emitFramePointer(builder, fixture.Frame, 96));
  llvm::Value *vaList = emitManualVaListInit(builder, fixture.Frame, 0, 48, 208);
  emitVarArgAlTestAndXmmSave(builder, module, fixture.Frame, fixture.Rax,
                             fixture.Zmm0, fixture.Zmm1, "done");
  builder.CreateCall(fixture.UseVaList, {vaList});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  return expect(summary.FunctionsDetected == 1,
                "unrelated spills hid the real XMM save area") &&
         expect(summary.FunctionsRewritten == 1,
                "unrelated spills prevented the XMM save-area rewrite") &&
         expect(info.has_value() && info->FixedGp == 6 &&
                    info->SaveAreaOffset == 208,
                "unrelated spills corrupted the recovered layout") &&
         expect(summary.RegisterSavesRemoved == 2,
                "unrelated spills were removed as vararg saves") &&
         expect(countVaStartCalls(*fixture.Function) == 1,
                "unrelated-spill case did not insert va_start");
}

struct PeeledGpVarArgFixture {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
};

// -O3 剥离 GP va_arg 的形态：R8/R9 保存在 base=208 的 +32/+40；va_start 块
// 先读 +32 并把 gp_offset 写成 40，后继单前驱块读 +40 并把 gp_offset 写成 48。
// addUnmatchedLoad=true 时在独立块里再加一条 +40 的读，且没有推进写，用于验证
// 完整性护栏会保守拒绝。
PeeledGpVarArgFixture buildPeeledGpVarArgFixture(
    llvm::Module &module, const llvm::Twine &name, llvm::IRBuilder<> &builder,
    bool addUnmatchedLoad) {
  llvm::LLVMContext &context = module.getContext();
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *i512Type = llvm::IntegerType::get(context, 512);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", i512Type, 0, 64);
  llvm::GlobalVariable *zmm1 =
      createRegisterGlobal(module, "ZMM1", i512Type, 0, 64);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "peeled_gp_sink");
  llvm::Function *useVaList = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false),
      llvm::GlobalValue::ExternalLinkage, "peeled_gp_use_va_list", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false),
      llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *xmmSave =
      llvm::BasicBlock::Create(context, "xmm_save", function);
  llvm::BasicBlock *peeled =
      llvm::BasicBlock::Create(context, "peeled_gp", function);
  llvm::BasicBlock *done =
      llvm::BasicBlock::Create(context, "done", function);
  llvm::IRBuilder<> localBuilder(entry);
  llvm::AllocaInst *frame = localBuilder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  auto framePointer = [&](uint64_t offset) {
    return localBuilder.CreateGEP(
        llvm::Type::getInt8Ty(context), frame,
        llvm::ConstantInt::get(i64Type, offset));
  };
  localBuilder.CreateStore(
      loadRegister(localBuilder, r8, "R8", "saved_r8"),
      framePointer(240));
  localBuilder.CreateStore(
      loadRegister(localBuilder, r9, "R9", "saved_r9"),
      framePointer(248));
  // O3 的剥离读可能排在 va_list 字段写之前；va_start 必须插到更早的位置。
  llvm::LoadInst *step0 = localBuilder.CreateLoad(
      i64Type, framePointer(240), "peeled_gp_step0");
  localBuilder.CreateStore(step0, sink);
  emitManualVaListInit(localBuilder, frame, 0, 40, 208);
  llvm::Value *al = localBuilder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0),
          llvm::Type::getInt8Ty(context), 64, 8),
      {rax, llvm::ConstantInt::get(i64Type, 0)}, "al");
  llvm::Value *alZero = localBuilder.CreateICmpEQ(
      al, llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0));
  localBuilder.CreateCondBr(alZero, peeled, xmmSave);

  localBuilder.SetInsertPoint(xmmSave);
  llvm::Value *savedZmm0 = localBuilder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128Type, 512, 128),
      {zmm0, llvm::ConstantInt::get(i64Type, 0)}, "saved_zmm0");
  localBuilder.CreateStore(savedZmm0, framePointer(256));
  llvm::Value *savedZmm1 = localBuilder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128Type, 512, 128),
      {zmm1, llvm::ConstantInt::get(i64Type, 0)}, "saved_zmm1");
  localBuilder.CreateStore(savedZmm1, framePointer(272));
  localBuilder.CreateBr(done);

  localBuilder.SetInsertPoint(peeled);
  llvm::LoadInst *step1 = localBuilder.CreateLoad(
      i64Type, framePointer(248), "peeled_gp_step1");
  localBuilder.CreateStore(step1, sink);
  localBuilder.CreateStore(llvm::ConstantInt::get(i32Type, 48),
                           framePointer(0));
  localBuilder.CreateBr(done);

  localBuilder.SetInsertPoint(done);
  localBuilder.CreateCall(useVaList, {framePointer(0)});
  if (addUnmatchedLoad) {
    llvm::BasicBlock *unmatched =
        llvm::BasicBlock::Create(context, "unmatched", function);
    localBuilder.CreateBr(unmatched);
    localBuilder.SetInsertPoint(unmatched);
    llvm::LoadInst *extra = localBuilder.CreateLoad(
        i64Type, framePointer(248), "unmatched_gp_step1");
    localBuilder.CreateStore(extra, sink);
    localBuilder.CreateRetVoid();
  } else {
    localBuilder.CreateRetVoid();
  }
  (void)builder;
  return PeeledGpVarArgFixture{function, frame};
}

bool hasDirectFrameLoad(const llvm::Function &function,
                        const llvm::AllocaInst *frame, uint64_t offset) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    const llvm::Value *pointer =
        load->getPointerOperand()->stripPointerCasts();
    if (pointer == frame && offset == 0) {
      return true;
    }
    const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer);
    if (gep == nullptr || gep->getNumOperands() != 2 ||
        gep->getPointerOperand()->stripPointerCasts() != frame) {
      continue;
    }
    const auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == offset) {
      return true;
    }
  }
  return false;
}

bool hasFrameGpBumpStore(const llvm::Function &function,
                         const llvm::AllocaInst *frame) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    const auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (constant == nullptr || !constant->getType()->isIntegerTy(32) ||
        constant->getZExtValue() != 48) {
      continue;
    }
    const llvm::Value *pointer =
        store->getPointerOperand()->stripPointerCasts();
    if (pointer == frame) {
      return true;
    }
    const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer);
    if (gep == nullptr || gep->getNumOperands() != 2 ||
        gep->getPointerOperand()->stripPointerCasts() != frame) {
      continue;
    }
    const auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == 0) {
      return true;
    }
  }
  return false;
}

bool testVarArgPrologueWithPeeledGpVaArgsRewritesToVaArg() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-peeled-gp", context);
  llvm::IRBuilder<> builder(context);
  PeeledGpVarArgFixture fixture = buildPeeledGpVarArgFixture(
      module, "vararg_peeled_gp", builder, /*addUnmatchedLoad=*/false);

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  unsigned vaStartIndex = 0;
  unsigned firstVaArgIndex = 0;
  bool sawVaStart = false;
  bool sawVaArg = false;
  unsigned index = 0;
  for (llvm::Instruction &inst : fixture.Function->getEntryBlock()) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName().starts_with("llvm.va_start")) {
      if (!sawVaStart) {
        vaStartIndex = index;
      }
      sawVaStart = true;
    }
    if (llvm::isa<llvm::VAArgInst>(inst) && !sawVaArg) {
      firstVaArgIndex = index;
      sawVaArg = true;
    }
    ++index;
  }
  unsigned vaArgCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(inst)) {
      ++vaArgCount;
    }
  }
  return expect(summary.FunctionsDetected == 1,
                "peeled GP va_arg prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "peeled GP va_arg prologue was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 4 &&
                    info->SaveAreaOffset == 208,
                "peeled GP va_arg prologue did not recover fixed_gp=4") &&
         expect(countVaStartCalls(*fixture.Function) == 1 &&
                    sawVaStart && sawVaArg && vaStartIndex < firstVaArgIndex,
                "va_start did not dominate the first va_arg") &&
         expect(vaArgCount == 2,
                "peeled save-area loads were not both replaced with va_arg") &&
         expect(!hasDirectFrameLoad(*fixture.Function, fixture.Frame, 240) &&
                    !hasDirectFrameLoad(*fixture.Function, fixture.Frame, 248),
                "peeled save-area loads survived the rewrite") &&
         expect(!hasFrameGpBumpStore(*fixture.Function, fixture.Frame),
                "peeled gp_offset=48 bump store survived the rewrite");
}

bool testVarArgPrologueWithUnmatchedSaveAreaLoadIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-unmatched-save-load", context);
  llvm::IRBuilder<> builder(context);
  PeeledGpVarArgFixture fixture = buildPeeledGpVarArgFixture(
      module, "vararg_unmatched_save_load", builder,
      /*addUnmatchedLoad=*/true);

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  unsigned vaArgCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(inst)) {
      ++vaArgCount;
    }
  }
  return expect(summary.FunctionsDetected == 0 &&
                    summary.FunctionsRewritten == 0 &&
                    summary.VaStartCallsInserted == 0 &&
                    summary.VaListFieldStoresRemoved == 0,
                "unmatched save-area load was not conservatively skipped") &&
         expect(countVaStartCalls(*fixture.Function) == 0 && vaArgCount == 0 &&
                    !notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function),
                "unmatched save-area load was partially rewritten");
}

struct IntegerOnlyVarArgFixture {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  llvm::GlobalVariable *Rsp = nullptr;
};

// GCC 纯整型 SysV va_start 序言：保存 RSI..R9 到 frame+152..184
//（SaveAreaOffset=144），同块只写 gp_offset/overflow_arg_area/reg_save_area，
// 不写 fp_offset、没有 XMM 保存区、也没有 test al,al。frame+200 的 RBX spill
// 落在 FP 保存区偏移区间里，模拟 FUN_2b3900 的 callee-saved 复用。
IntegerOnlyVarArgFixture buildIntegerOnlyVarArgFixture(
    llvm::Module &module, const llvm::Twine &name, llvm::IRBuilder<> &builder,
    bool emitOverflowArea, uint64_t overflowOffset, uint64_t regSaveOffset) {
  llvm::LLVMContext &context = module.getContext();
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *savedRegisters[] = {
      createRegisterGlobal(module, "RSI"), createRegisterGlobal(module, "RDX"),
      createRegisterGlobal(module, "RCX"), createRegisterGlobal(module, "R8"),
      createRegisterGlobal(module, "R9")};
  llvm::Function *useVaList = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false),
      llvm::GlobalValue::ExternalLinkage, "integer_only_use_va_list", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false),
      llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  builder.SetInsertPoint(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  for (unsigned index = 0; index < 5; ++index) {
    builder.CreateStore(
        loadRegister(builder, savedRegisters[index],
                     savedRegisters[index]->getName().str(), "saved_gp"),
        emitFramePointer(builder, frame, 152 + 8 * index));
  }
  // FP 保存区区间里的无关 store：纯整型序言没有 XMM 保存区，这个偏移区间
  // 可能被 callee-saved spill 复用，不能被当成"非 XMM 的 FP 保存"而放弃。
  builder.CreateStore(loadRegister(builder, rbx, "RBX", "saved_rbx"),
                      emitFramePointer(builder, frame, 200));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 8),
                      emitFramePointer(builder, frame, 0));
  if (emitOverflowArea) {
    llvm::Value *entrySp =
        builder.CreateLoad(i64Type, rsp, "RSP.entry");
    llvm::Value *overflow = builder.CreateAdd(
        entrySp, llvm::ConstantInt::get(i64Type, overflowOffset),
        "overflow_arg_area");
    builder.CreateStore(overflow, emitFramePointer(builder, frame, 8));
  }
  builder.CreateStore(
      builder.CreatePtrToInt(emitFramePointer(builder, frame, regSaveOffset),
                             i64Type),
      emitFramePointer(builder, frame, 16));
  builder.CreateCall(useVaList, {emitFramePointer(builder, frame, 0)});
  builder.CreateRetVoid();
  return IntegerOnlyVarArgFixture{function, frame, rsp};
}

bool testIntegerOnlyVarArgPrologueBecomesVaStart() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-integer-only", context);
  llvm::IRBuilder<> builder(context);
  IntegerOnlyVarArgFixture fixture = buildIntegerOnlyVarArgFixture(
      module, "integer_only_vararg", builder, /*emitOverflowArea=*/true,
      /*overflowOffset=*/8, /*regSaveOffset=*/144);

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*fixture.Function);
  bool overflowStoreRemains = false;
  bool rspLoadRemains = false;
  for (llvm::Instruction &inst : llvm::instructions(*fixture.Function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
          store->getPointerOperand()->stripPointerCasts());
      auto *index =
          gep == nullptr ? nullptr
                         : llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
      if (gep != nullptr &&
          gep->getPointerOperand()->stripPointerCasts() == fixture.Frame &&
          index != nullptr && index->getZExtValue() == 8) {
        overflowStoreRemains = true;
      }
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == fixture.Rsp) {
        rspLoadRemains = true;
      }
    }
  }
  return expect(summary.FunctionsDetected == 1,
                "integer-only vararg prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "integer-only vararg prologue was not rewritten") &&
         expect(notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function),
                "integer-only vararg metadata missing") &&
         expect(info.has_value() && info->FixedGp == 1 &&
                    info->SaveAreaOffset == 144,
                "integer-only vararg layout was not recovered") &&
         expect(summary.RegisterSavesRemoved == 5,
                "integer-only vararg GP saves were not removed") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*fixture.Function) == 1,
                "integer-only vararg did not insert llvm.va_start") &&
         expect(summary.VaListFieldStoresRemoved == 3,
                "integer-only vararg field stores were not all removed") &&
         expect(!overflowStoreRemains,
                "integer-only overflow_arg_area store survived") &&
         expect(!rspLoadRemains,
                "integer-only overflow_arg_area chain still reads RSP");
}

bool testIntegerOnlyVarArgPrologueRejectsIncompleteTriple() {
  struct RejectedCase {
    const char *Name;
    bool EmitOverflowArea;
    uint64_t OverflowOffset;
    uint64_t RegSaveOffset;
  };
  const RejectedCase cases[] = {
      {"missing_overflow", false, 8, 144},
      {"wrong_overflow", true, 16, 144},
      {"wrong_reg_save", true, 8, 152},
  };
  bool ok = true;
  for (const RejectedCase &testCase : cases) {
    llvm::LLVMContext context;
    llvm::Module module(
        (std::string("vararg-rewrite-integer-only-") + testCase.Name).c_str(),
        context);
    llvm::IRBuilder<> builder(context);
    IntegerOnlyVarArgFixture fixture = buildIntegerOnlyVarArgFixture(
        module, (std::string("integer_only_") + testCase.Name).c_str(), builder,
        testCase.EmitOverflowArea, testCase.OverflowOffset,
        testCase.RegSaveOffset);
    notdec::bin2llvm::NativeVarArgRewriteSummary summary =
        notdec::bin2llvm::runNativeVarArgRewrite(module);
    unsigned vaStarts = countVaStartCalls(*fixture.Function);
    bool skipped = summary.FunctionsDetected == 0 &&
                   summary.FunctionsRewritten == 0 &&
                   summary.VaListFieldStoresRemoved == 0 &&
                   summary.VaStartCallsInserted == 0 && vaStarts == 0 &&
                   !notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function) &&
                   countManualVaListConstantStores(*fixture.Function, 0) == 1;
    std::string message = std::string("integer-only vararg case '") +
                          testCase.Name +
                          "' was not conservatively skipped";
    ok &= expect(skipped, message.c_str());
  }
  return ok;
}

struct OverflowScratchVarArgFixture {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  llvm::GlobalVariable *Rsp = nullptr;
  llvm::GlobalVariable *Rcx = nullptr;
};

// 完整 SysV va_start（GP+XMM 保存区、AL 守卫）把 overflow_arg_area 先写进
// @RCX 中转，再写 va_list+8，然后做间接调用。外部调用/间接调用会冲掉
// caller-saved @RCX，因此这条中转 store 在 va_start 改写后应可删除。
OverflowScratchVarArgFixture buildOverflowScratchVarArgFixture(
    llvm::Module &module, const llvm::Twine &name, llvm::IRBuilder<> &builder,
    bool readScratchAfterStore) {
  llvm::LLVMContext &context = module.getContext();
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  VarArgTestFixture base = buildVarArgTestFixture(module, name, builder, true);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *scratchSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "overflow_scratch_sink");
  auto *targetSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "overflow_scratch_target");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Value *entrySp = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *overflow = builder.CreateAdd(
      entrySp, llvm::ConstantInt::get(i64Type, 240), "overflow_arg_area");
  storeRegister(builder, rcx, overflow, "RCX");
  if (readScratchAfterStore) {
    llvm::Value *scratchRead =
        loadRegister(builder, rcx, "RCX", "rcx.explicit.read");
    builder.CreateStore(scratchRead, scratchSink);
  }
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 8),
                      emitFramePointer(builder, base.Frame, 0));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 48),
                      emitFramePointer(builder, base.Frame, 4));
  builder.CreateStore(overflow, emitFramePointer(builder, base.Frame, 8));
  builder.CreateStore(
      builder.CreatePtrToInt(emitFramePointer(builder, base.Frame, 208),
                             i64Type),
      emitFramePointer(builder, base.Frame, 16));
  emitVarArgAlTestAndXmmSave(builder, module, base.Frame, base.Rax, base.Zmm0,
                             base.Zmm1, "overflow_scratch_done");
  llvm::Value *target =
      builder.CreateLoad(ptrType, targetSlot, "overflow_scratch.fp");
  builder.CreateCall(voidType, target);
  builder.CreateRetVoid();
  return OverflowScratchVarArgFixture{base.Function, base.Frame, rsp, rcx};
}

bool hasStoreToRegister(llvm::Function &function,
                        const llvm::GlobalVariable *global) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == global) {
      return true;
    }
  }
  return false;
}

bool hasLoadFromRegister(llvm::Function &function,
                         const llvm::GlobalVariable *global) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load != nullptr &&
        load->getPointerOperand()->stripPointerCasts() == global) {
      return true;
    }
  }
  return false;
}

bool testFullSysVOverflowScratchStoreIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-overflow-scratch", context);
  llvm::IRBuilder<> builder(context);
  OverflowScratchVarArgFixture fixture = buildOverflowScratchVarArgFixture(
      module, "full_sysv_overflow_scratch", builder,
      /*readScratchAfterStore=*/false);

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 1,
                "full SysV va_start scratch prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "full SysV va_start scratch prologue was not rewritten") &&
         expect(notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function),
                "full SysV va_start scratch metadata missing") &&
         expect(countVaStartCalls(*fixture.Function) == 1,
                "full SysV va_start scratch case did not insert va_start") &&
         expect(summary.VaListFieldStoresRemoved == 4,
                "full SysV va_start field stores were not all removed") &&
         expect(!hasStoreToRegister(*fixture.Function, fixture.Rcx),
                "dead overflow_arg_area temporary store to @RCX survived") &&
         expect(!hasLoadFromRegister(*fixture.Function, fixture.Rsp),
                "dead overflow_arg_area chain still reads @RSP");
}

bool testFullSysVOverflowScratchExplicitReadIsKept() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite-overflow-scratch-read", context);
  llvm::IRBuilder<> builder(context);
  OverflowScratchVarArgFixture fixture = buildOverflowScratchVarArgFixture(
      module, "full_sysv_overflow_scratch_read", builder,
      /*readScratchAfterStore=*/true);

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 1,
                "read-overflow scratch case was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "read-overflow scratch case was not rewritten") &&
         expect(summary.VaListFieldStoresRemoved == 4,
                "read-overflow scratch case did not remove va_list fields") &&
         expect(hasStoreToRegister(*fixture.Function, fixture.Rcx),
                "temporary @RCX store was deleted despite an explicit read") &&
         expect(hasLoadFromRegister(*fixture.Function, fixture.Rsp),
                "dead overflow_arg_area chain was erased despite @RCX read");
}

bool testVarArgPrologueBecomesVaStart() {
  llvm::LLVMContext context;
  llvm::Module module("vararg-rewrite", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *i512Type = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", i512Type, 0, 64);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "sink");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *useVaList = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false),
      llvm::GlobalValue::ExternalLinkage, "use_va_list", module);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "native_vararg_wrapper", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *xmmSave =
      llvm::BasicBlock::Create(context, "xmm_save", function);
  llvm::BasicBlock *done = llvm::BasicBlock::Create(context, "done", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(llvm::Type::getInt8Ty(context),
                                               400),
                           nullptr, "frame");
  auto framePointer = [&](uint64_t offset) {
    return builder.CreateGEP(llvm::Type::getInt8Ty(context), frame,
                             llvm::ConstantInt::get(i64Type, offset));
  };
  // 固定参数 RDI 直接读（保持它是固定参数）。
  llvm::Value *fixed = loadRegister(builder, rdi, "RDI", "fixed");
  builder.CreateStore(fixed, sink);
  // 保存区：R8/R9 落在 base=208 的 +32/+40（gp_offset=8 → 1 个固定 GP 参数）。
  llvm::Function *partialReadI64 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, llvm::PointerType::get(context, 0), i64Type, 64, 64);
  llvm::Value *savedR8 = loadRegister(builder, r8, "R8", "saved_r8");
  builder.CreateStore(savedR8, framePointer(240));
  llvm::Value *savedR9 = loadRegister(builder, r9, "R9", "saved_r9");
  builder.CreateStore(savedR9, framePointer(248));
  // 手写 va_list（+0 gp_offset、+4 fp_offset、+8 overflow、+16 reg_save_area）。
  llvm::GlobalVariable *overflow = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "overflow_area");
  llvm::Value *overflowValue = loadRegister(builder, overflow, "overflow");
  builder.CreateStore(llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 8),
                      framePointer(0));
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 48),
      framePointer(4));
  builder.CreateStore(overflowValue, framePointer(8));
  builder.CreateStore(
      builder.CreatePtrToInt(framePointer(208), i64Type), framePointer(16));
  // AL 测试（test al, al）→ 条件保存 XMM。
  llvm::Value *al = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0),
          llvm::Type::getInt8Ty(context), 64, 8),
      {rax, llvm::ConstantInt::get(i64Type, 0)}, "al");
  llvm::Value *alZero = builder.CreateICmpEQ(
      al, llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0));
  builder.CreateCondBr(alZero, done, xmmSave);
  builder.SetInsertPoint(xmmSave);
  llvm::Value *savedZmm = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128Type, 512, 128),
      {zmm0, llvm::ConstantInt::get(i64Type, 0)}, "saved_zmm0");
  builder.CreateStore(savedZmm, framePointer(256));
  builder.CreateBr(done);
  builder.SetInsertPoint(done);
  builder.CreateCall(useVaList, {framePointer(0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteOptions options;
  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module, options);

  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  unsigned vaStarts = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName().starts_with("llvm.va_start")) {
      ++vaStarts;
    }
  }
  bool rawVarArgReads = false;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load != nullptr &&
        (load->getPointerOperand()->stripPointerCasts() == r8 ||
         load->getPointerOperand()->stripPointerCasts() == r9 ||
         load->getPointerOperand()->stripPointerCasts() == zmm0)) {
      rawVarArgReads = true;
    }
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> read =
        call == nullptr ? std::nullopt
                        : notdec::bin2llvm::parseNativeRegisterPartialRead(*call);
    if (read.has_value() && read->Global != nullptr &&
        (read->Global == r8 || read->Global == r9 || read->Global == zmm0)) {
      rawVarArgReads = true;
    }
  }

  return expect(summary.FunctionsDetected == 1,
                "vararg prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "vararg prologue was not rewritten") &&
         expect(notdec::bin2llvm::isNativeVarArgFunction(*function),
                "vararg metadata missing") &&
         expect(info.has_value() && info->FixedGp == 1,
                "vararg fixed_gp was not recovered") &&
         expect(vaStarts == 1, "llvm.va_start was not inserted") &&
         expect(!rawVarArgReads,
                "vararg register reads survived the rewrite");
  // 注意：此刻函数类型还没改成变参（签名重写在 summary SSA 里做），
  // llvm.va_start 在非变参函数里会被 verifier 拒绝，所以这里先不 verify。

  // 走完整 summary SSA：签名要带 ...（固定参数只剩 RDI）。
  llvm::Function *rewritten = module.getFunction("native_vararg_wrapper");
  if (!expect(rewritten != nullptr, "vararg function missing after SSA")) {
    return false;
  }
  notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *finalFunction = module.getFunction("native_vararg_wrapper");
  return expect(finalFunction != nullptr, "vararg function lost after SSA") &&
         expect(finalFunction->isVarArg(),
                "vararg function signature is not variadic") &&
         expect(finalFunction->arg_size() == 1,
                "vararg function kept garbage fixed parameters") &&
         verifyOk(module, "module failed verifier after vararg SSA");
}

bool testManualVaArgDiamondBecomesVaArgInstruction() {
  llvm::LLVMContext context;
  llvm::Module module("manual-va-arg-fold", context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);

  auto buildConsumer = [&](llvm::StringRef name, llvm::Type *valueType,
                           uint64_t limit, uint64_t regStride,
                           uint64_t fieldOffset, bool withBump) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                {ptrType, ptrType}, false),
        llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::Argument *ap = function->getArg(0);
    llvm::Argument *sink = function->getArg(1);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *reg = llvm::BasicBlock::Create(context, "reg", function);
    llvm::BasicBlock *stack =
        llvm::BasicBlock::Create(context, "stack", function);
    llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", function);
    llvm::IRBuilder<> builder(entry);
    auto field = [&](uint64_t offset) {
      return builder.CreateGEP(llvm::Type::getInt8Ty(context), ap,
                               llvm::ConstantInt::get(i64Type, offset));
    };
    llvm::Value *offField = field(fieldOffset);
    llvm::Value *overflowField = field(8);
    llvm::Value *regSaveField = field(16);
    llvm::Value *off = builder.CreateLoad(i32Type, offField, "off");
    llvm::Value *cmp = builder.CreateICmpULT(
        off, llvm::ConstantInt::get(i32Type, limit));
    builder.CreateCondBr(cmp, reg, stack);
    builder.SetInsertPoint(reg);
    llvm::Value *base = builder.CreateLoad(ptrType, regSaveField, "reg_save");
    llvm::Value *index = builder.CreateZExt(off, i64Type);
    llvm::Value *addr =
        builder.CreateGEP(llvm::Type::getInt8Ty(context), base, index);
    if (withBump) {
      llvm::Value *next =
          builder.CreateAdd(off, llvm::ConstantInt::get(i32Type, regStride));
      builder.CreateStore(next, offField);
    }
    llvm::Value *v1 = builder.CreateLoad(valueType, addr, "v1");
    builder.CreateBr(join);
    builder.SetInsertPoint(stack);
    llvm::Value *overflow =
        builder.CreateLoad(ptrType, overflowField, "overflow");
    llvm::Value *q2 = builder.CreateGEP(llvm::Type::getInt8Ty(context), overflow,
                                        llvm::ConstantInt::get(i64Type, 8));
    builder.CreateStore(q2, overflowField);
    llvm::Value *v2 = builder.CreateLoad(valueType, q2, "v2");
    builder.CreateBr(join);
    builder.SetInsertPoint(join);
    llvm::PHINode *phi = builder.CreatePHI(valueType, 2, "v");
    phi->addIncoming(v1, reg);
    phi->addIncoming(v2, stack);
    builder.CreateStore(phi, sink);
    builder.CreateRetVoid();
    return function;
  };

  buildConsumer("va_arg_gp", i32Type, 48, 8, 0, /*withBump=*/true);
  buildConsumer("va_arg_fp", doubleType, 176, 16, 4, /*withBump=*/true);
  buildConsumer("va_arg_incomplete", i32Type, 48, 8, 0, /*withBump=*/false);

  llvm::Function *gp = module.getFunction("va_arg_gp");
  llvm::Function *fp = module.getFunction("va_arg_fp");
  llvm::Function *incomplete = module.getFunction("va_arg_incomplete");
  uint64_t folded = notdec::bin2llvm::foldManualVaArgSequences(module);

  auto vaArgs = [](llvm::Function &function) {
    std::vector<llvm::VAArgInst *> found;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *vaArg = llvm::dyn_cast<llvm::VAArgInst>(&inst)) {
        found.push_back(vaArg);
      }
    }
    return found;
  };

  return expect(folded == 2, "manual va_arg diamonds were not folded") &&
         expect(vaArgs(*gp).size() == 1 &&
                    vaArgs(*gp).front()->getType() == i32Type,
                "GP va_arg diamond was not folded to an i32 va_arg") &&
         expect(vaArgs(*fp).size() == 1 &&
                    vaArgs(*fp).front()->getType() == doubleType,
                "FP va_arg diamond was not folded to a double va_arg") &&
         expect(vaArgs(*incomplete).empty(),
                "incomplete va_arg sequence must be left alone") &&
         verifyOk(module, "module failed verifier after va_arg folding");
}

// 变参槽里"依赖 unknown 占位"的实参：默认走 vararg_unknown → poison（外部
// callee 的既定表示）；打开 UnprovenVarArgBareRead 后改成调用点寄存器读
// （partial_read / load @REG）：保留寄存器/位段/位置，也不毒化。寄存器值
// 表示准则：接口值 > 寄存器读 > unknown。
bool testUnprovenVarArgSlotUsesBareRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-unproven-vararg-bare-read", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *i64Type = llvm::Type::getInt64Ty(context);

  auto *calleeType = llvm::FunctionType::get(i64Type, {}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::FunctionCallee gap = module.getOrInsertFunction(
      "notdec.unknown.i64", llvm::FunctionType::get(i64Type, {}, false));

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "unproven_vararg_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 2), "RSI");
  storeRegister(builder, rdx, llvm::ConstantInt::get(i64Type, 3), "RDX");
  // R8/R9 的变参尾巴依赖 unknown 占位（真实二进制的形态：值来自上一次调用的
  // 未知结果），默认会被换成 vararg_unknown 再降级成 poison。
  llvm::Value *unknown = builder.CreateCall(gap, {}, "gap");
  storeRegister(builder, rcx, unknown, "RCX");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterEliminationOptions options;
  options.UnprovenVarArgBareRead = true;
  auto summary =
      notdec::bin2llvm::runNativeRegisterElimination(module, options);
  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  llvm::Function *rewritten = module.getFunction("unproven_vararg_caller");
  llvm::CallInst *rewrittenCall = nullptr;
  if (rewritten != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "__fprintf_chk") {
        rewrittenCall = candidate;
      }
    }
  }
  bool bareReadArgument = false;
  if (rewrittenCall != nullptr) {
    for (llvm::Value *arg : rewrittenCall->args()) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(arg);
      if (load == nullptr) {
        continue;
      }
      if (load->getPointerOperand()->stripPointerCasts() != rcx ||
          load->getMetadata("notdec.register.summary_ssa.vararg_read") ==
              nullptr) {
        continue;
      }
      bareReadArgument = true;
    }
  }

  return expect(rewrittenCall != nullptr, "unproven vararg call missing") &&
         expect(summary.VarArgBareReads >= 1,
                "unproven vararg slot was not materialized as a bare read") &&
         expect(bareReadArgument,
                "unproven vararg slot argument is not the call-site bare read") &&
         expect(cleanup.VarArgUnknownHelpersLowered == 0,
                "bare-read path still produced a vararg_unknown helper") &&
         verifyOk(module,
                  "module failed verifier after unproven vararg bare read");
}

bool testInternalVarArgCallsiteNarrowsIntegerAndZeroAlFloatSlots() {
  llvm::LLVMContext context;
  llvm::Module module("internal-vararg-callsite-narrow", context);
  attachTestIntegerAndFloatVarArgAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *zmmType = llvm::IntegerType::get(context, 512);
  (void)createRegisterGlobal(module, "ZMM0", zmmType, 4608, 64);
  (void)createRegisterGlobal(module, "ZMM1", zmmType, 4672, 64);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  // 内部 vararg callee：仅固定使用 RDI，且把 va_list 传给外部消费者。
  llvm::Function *extConsumer = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "ext_vprintf", module);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "internal_log", module);
  callee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context, {llvm::MDString::get(context, "fixed_gp=1")}));
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *fmt = loadRegister(builder, rdi, "RDI", "fmt");
    llvm::Value *sinkPtr = builder.CreateIntToPtr(fmt, ptrType);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), sinkPtr);
    llvm::AllocaInst *va = builder.CreateAlloca(i64Type, nullptr, "va");
    llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::vastart, {ptrType});
    builder.CreateCall(vaStart, {va});
    builder.CreateCall(extConsumer, {va});
    builder.CreateRetVoid();
  }

  // caller：只写 RDI、RSI，并把 AL 清 0；不写 RDX/RCX/R8/R9 与 ZMM0/ZMM1。
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "caller_narrow", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 4096), "RDI");
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 42), "RSI");
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 0), "RAX");
    builder.CreateCall(voidType, callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenCaller = module.getFunction("caller_narrow");
  llvm::CallBase *callsite = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "internal_log") {
        callsite = candidate;
      }
    }
  }
  return expect(callsite != nullptr, "internal vararg callsite missing") &&
         expect(callsite->arg_size() == 2,
                "internal vararg callsite did not narrow to RDI+RSI only") &&
         verifyOk(module,
                  "module failed verifier after internal vararg narrowing");
}

bool testInternalVarArgCallsiteKeepsFloatSlotWhenAlNonZero() {
  llvm::LLVMContext context;
  llvm::Module module("internal-vararg-callsite-float", context);
  attachTestIntegerAndFloatVarArgAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 4608, 64);
  (void)createRegisterGlobal(module, "ZMM1", zmmType, 4672, 64);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *extConsumer = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "ext_vprintf", module);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "internal_log_f", module);
  callee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context, {llvm::MDString::get(context, "fixed_gp=1")}));
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *fmt = loadRegister(builder, rdi, "RDI", "fmt");
    llvm::Value *sinkPtr = builder.CreateIntToPtr(fmt, ptrType);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), sinkPtr);
    llvm::AllocaInst *va = builder.CreateAlloca(i64Type, nullptr, "va");
    llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::vastart, {ptrType});
    builder.CreateCall(vaStart, {va});
    builder.CreateCall(extConsumer, {va});
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "caller_float", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 4096), "RDI");
    llvm::StoreInst *zmmStore = storeRegister(
        builder, zmm0,
        llvm::ConstantInt::get(zmmType,
                               llvm::APInt(512, 0x3ff0000000000000ULL)),
        "ZMM0");
    zmmStore->setMetadata(
        "notdec.register.float_write",
        llvm::MDNode::get(context, llvm::MDString::get(context, "1")));
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 1), "RAX");
    builder.CreateCall(voidType, callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeRegisterElimination(module);
  llvm::Function *rewrittenCaller = module.getFunction("caller_float");
  llvm::CallBase *callsite = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "internal_log_f") {
        callsite = candidate;
      }
    }
  }
  return expect(callsite != nullptr, "float internal vararg callsite missing") &&
         expect(callsite->arg_size() == 2,
                "float internal vararg callsite did not keep RDI+ZMM0 only") &&
         expect(callsite->getArgOperand(1)->getType()->isDoubleTy(),
                "float internal vararg slot is not double") &&
         verifyOk(module,
                  "module failed verifier after float internal vararg narrowing");
}

bool testInterfacePruningDropsUnusedInternalVarArgTail() {
  llvm::LLVMContext context;
  llvm::Module module("pruning-unused-internal-vararg", context);
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, true);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "unused_vararg", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *va = builder.CreateAlloca(i64Type, nullptr, "va");
    llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::vastart, {ptrType});
    builder.CreateCall(vaStart, {va});
    llvm::Value *sinkPtr = builder.CreateIntToPtr(callee->getArg(0), ptrType);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), sinkPtr);
    builder.CreateRetVoid();
  }

  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "caller_unused_vararg",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *junk = loadRegister(builder, r9, "R9", "junk_r9");
    builder.CreateCall(calleeType, callee,
                       {caller->getArg(0), junk,
                        llvm::ConstantInt::get(i64Type, 99)});
    builder.CreateRetVoid();
  }

  auto pruning = notdec::bin2llvm::analyzeNativeInterface(module);
  (void)notdec::bin2llvm::materializeNativeInterfaces(module, pruning);

  llvm::Function *rewrittenCaller = module.getFunction("caller_unused_vararg");
  llvm::CallBase *callsite = nullptr;
  bool hasR9Load = false;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getPointerOperand()->stripPointerCasts() == r9) {
          hasR9Load = true;
        }
      }
      auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "unused_vararg") {
        callsite = candidate;
      }
    }
  }
  return expect(pruning.PrunedVarArgTails.count("unused_vararg") != 0,
                "unused internal vararg callee was not marked for tail pruning") &&
         expect(callsite != nullptr, "pruned vararg callsite missing") &&
         expect(callsite->arg_size() == 1,
                "unused internal vararg tail args were not dropped") &&
         expect(!hasR9Load,
                "dead R9 register read survived after pruning vararg tail") &&
         verifyOk(module,
                  "module failed verifier after pruning unused vararg tail");
}

void attachPromotedVarArgLayout(llvm::Function &function, uint64_t fixedGp,
                                uint64_t saveAreaOffset,
                                uint64_t vaListOffset) {
  llvm::LLVMContext &context = function.getContext();
  std::vector<llvm::Metadata *> fields{
      llvm::MDString::get(context, "fixed_gp=" + std::to_string(fixedGp)),
      llvm::MDString::get(context, "fixed_fp=0"),
      llvm::MDString::get(
          context, "save_area=" + std::to_string(saveAreaOffset)),
      llvm::MDString::get(context,
                          "va_list=" + std::to_string(vaListOffset)),
      llvm::MDString::get(context, "saved="),
  };
  function.setMetadata("notdec.vararg",
                       llvm::MDNode::get(context, fields));
}

llvm::CallInst *emitPromotedVaStart(llvm::Module &module,
                                    llvm::IRBuilder<> &builder,
                                    llvm::Value *apPtr) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Function *vaStart = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::vastart,
      {llvm::PointerType::get(context, 0)});
  return builder.CreateCall(vaStart, {apPtr});
}

bool frameRangeStoreRemains(const llvm::Function &function,
                            const llvm::AllocaInst *frame, uint64_t begin,
                            uint64_t end) {
  for (const llvm::Instruction &instruction :
       llvm::instructions(function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (store == nullptr) {
      continue;
    }
    const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
        store->getPointerOperand()->stripPointerCasts());
    if (gep == nullptr || gep->getNumOperands() != 2 ||
        gep->getPointerOperand()->stripPointerCasts() != frame) {
      continue;
    }
    const auto *index =
        llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() >= begin &&
        index->getZExtValue() < end) {
      return true;
    }
  }
  return false;
}

struct PromotedVaArgFixture {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  llvm::GlobalVariable *Rsp = nullptr;
};

PromotedVaArgFixture buildPromotedVaArgSharedJoin(
    llvm::Module &module, llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".sink").str());
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, name, module);
  attachPromotedVarArgLayout(*function, /*fixedGp=*/4,
                             /*saveAreaOffset=*/224,
                             /*vaListOffset=*/96);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *reg =
      llvm::BasicBlock::Create(context, "reg", function);
  llvm::BasicBlock *stack =
      llvm::BasicBlock::Create(context, "stack", function);
  llvm::BasicBlock *join =
      llvm::BasicBlock::Create(context, "join", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  auto *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 400), nullptr, "frame");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *saveInteger = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 224), i64Type, "save.int");
  llvm::Value *ovfInitial = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8), "ovf.initial");
  emitPromotedVaStart(module, builder,
                      emitFramePointer(builder, frame, 96));
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  auto *gpPhi = builder.CreatePHI(i8Type, 2, "gp.phi");
  auto *ovfPhi = builder.CreatePHI(i64Type, 2, "ovf.phi");
  gpPhi->addIncoming(llvm::ConstantInt::get(i8Type, 32), entry);
  ovfPhi->addIncoming(ovfInitial, entry);
  llvm::Value *limit =
      builder.CreateICmpULT(gpPhi, llvm::ConstantInt::get(i8Type, 48));
  builder.CreateCondBr(limit, reg, stack);

  builder.SetInsertPoint(reg);
  llvm::Value *gpNext = builder.CreateAdd(
      gpPhi, llvm::ConstantInt::get(i8Type, 8), "gp.next");
  llvm::Value *gpWide = builder.CreateZExt(gpPhi, i64Type, "gp.wide");
  llvm::Value *regAddress =
      builder.CreateAdd(saveInteger, gpWide, "reg.addr");
  llvm::Value *regLow =
      builder.CreateTrunc(regAddress, i32Type, "reg.low");
  llvm::Value *regHighShift = builder.CreateLShr(
      regAddress, llvm::ConstantInt::get(i64Type, 32), "reg.high.shift");
  llvm::Value *regHigh =
      builder.CreateTrunc(regHighShift, i32Type, "reg.high");
  builder.CreateBr(join);

  builder.SetInsertPoint(stack);
  llvm::Value *ovfNext = builder.CreateAdd(
      ovfPhi, llvm::ConstantInt::get(i64Type, 8), "ovf.next");
  llvm::Value *stackLow =
      builder.CreateTrunc(ovfPhi, i32Type, "stack.low");
  llvm::Value *stackHighShift = builder.CreateLShr(
      ovfPhi, llvm::ConstantInt::get(i64Type, 32), "stack.high.shift");
  llvm::Value *stackHigh =
      builder.CreateTrunc(stackHighShift, i32Type, "stack.high");
  builder.CreateBr(join);

  builder.SetInsertPoint(join);
  auto *addressLow = builder.CreatePHI(i32Type, 2, "address.low");
  auto *addressHigh = builder.CreatePHI(i32Type, 2, "address.high");
  auto *gpLatch = builder.CreatePHI(i8Type, 2, "gp.latch");
  auto *ovfLatch = builder.CreatePHI(i64Type, 2, "ovf.latch");
  addressLow->addIncoming(regLow, reg);
  addressLow->addIncoming(stackLow, stack);
  addressHigh->addIncoming(regHigh, reg);
  addressHigh->addIncoming(stackHigh, stack);
  gpLatch->addIncoming(gpNext, reg);
  gpLatch->addIncoming(gpPhi, stack);
  ovfLatch->addIncoming(ovfPhi, reg);
  ovfLatch->addIncoming(ovfNext, stack);
  llvm::Value *wideLow =
      builder.CreateZExt(addressLow, i64Type, "address.low.wide");
  llvm::Value *wideHigh =
      builder.CreateZExt(addressHigh, i64Type, "address.high.wide");
  llvm::Value *shiftedHigh = builder.CreateShl(
      wideHigh, llvm::ConstantInt::get(i64Type, 32),
      "address.high.shift");
  llvm::Value *address =
      builder.CreateOr(wideLow, shiftedHigh, "address");
  if (auto *disjoint =
          llvm::dyn_cast<llvm::PossiblyDisjointInst>(address)) {
    disjoint->setIsDisjoint(true);
  }
  llvm::Value *addressPointer =
      builder.CreateIntToPtr(address, ptrType, "address.ptr");
  llvm::LoadInst *value =
      builder.CreateLoad(i64Type, addressPointer, "va.value");
  builder.CreateStore(value, sink);
  gpPhi->addIncoming(gpLatch, join);
  ovfPhi->addIncoming(ovfLatch, join);
  llvm::Value *finished = builder.CreateICmpEQ(
      value, llvm::ConstantInt::get(i64Type, 0), "finished");
  builder.CreateCondBr(finished, exit, header);

  builder.SetInsertPoint(exit);
  llvm::Value *gpOut =
      builder.CreateZExt(gpLatch, i32Type, "gp.out");
  builder.CreateStore(gpOut, emitFramePointer(builder, frame, 96));
  builder.CreateStore(ovfLatch, emitFramePointer(builder, frame, 104));
  builder.CreateRetVoid();

  return PromotedVaArgFixture{function, frame, rsp};
}

bool testRegisterPromotedVaArgLoopSharedJoinFoldsToVaArg() {
  llvm::LLVMContext context;
  llvm::Module module("register-promoted-vaarg-shared-join", context);
  PromotedVaArgFixture fixture =
      buildPromotedVaArgSharedJoin(module, "promoted_shared_join");
  uint64_t folded =
      notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  bool rspLoadRemains = false;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (load->getPointerOperand()->stripPointerCasts() == fixture.Rsp) {
        rspLoadRemains = true;
      }
    }
  }
  return expect(folded == 1,
                "register-promoted shared-join va_arg was not folded") &&
         expect(vaArgs == 1,
                "register-promoted shared-join did not produce one va_arg") &&
         expect(!frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                        120),
                "register-promoted shared-join writeback stores survived") &&
         expect(!rspLoadRemains,
                "register-promoted shared-join RSP read is not dead") &&
         verifyOk(module,
                  "module failed verifier after shared-join va_arg fold");
}

PromotedVaArgFixture buildPromotedVaArgTailDuplicated(
    llvm::Module &module, llvm::StringRef name, bool escapeOverflow) {
  llvm::LLVMContext &context = module.getContext();
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".sink").str());
  auto *escape = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".escape").str());
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, name, module);
  attachPromotedVarArgLayout(*function, /*fixedGp=*/4,
                             /*saveAreaOffset=*/224,
                             /*vaListOffset=*/96);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *reg =
      llvm::BasicBlock::Create(context, "reg", function);
  llvm::BasicBlock *stack =
      llvm::BasicBlock::Create(context, "stack", function);
  llvm::BasicBlock *latch =
      llvm::BasicBlock::Create(context, "latch", function);

  llvm::IRBuilder<> builder(entry);
  auto *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *saveInteger = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 224), i64Type, "save.int");
  llvm::Value *ovfInitial = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8), "ovf.initial");
  emitPromotedVaStart(module, builder,
                      emitFramePointer(builder, frame, 96));
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  auto *gpPhi = builder.CreatePHI(i32Type, 2, "gp.phi");
  auto *ovfPhi = builder.CreatePHI(i64Type, 2, "ovf.phi");
  gpPhi->addIncoming(llvm::ConstantInt::get(i32Type, 32), entry);
  ovfPhi->addIncoming(ovfInitial, entry);
  llvm::Value *limit = builder.CreateICmpULT(
      gpPhi, llvm::ConstantInt::get(i32Type, 48));
  builder.CreateCondBr(limit, reg, stack);

  builder.SetInsertPoint(reg);
  llvm::Value *gpNext = builder.CreateAdd(
      gpPhi, llvm::ConstantInt::get(i32Type, 8), "gp.next");
  llvm::Value *gpWide =
      builder.CreateZExt(gpPhi, i64Type, "gp.wide");
  llvm::Value *regAddress =
      builder.CreateAdd(saveInteger, gpWide, "reg.addr");
  llvm::Value *regAddressPointer =
      builder.CreateIntToPtr(regAddress, ptrType, "reg.addr.ptr");
  llvm::LoadInst *regLoad =
      builder.CreateLoad(i64Type, regAddressPointer, "reg.value");
  builder.CreateStore(regLoad, sink);
  builder.CreateBr(latch);

  builder.SetInsertPoint(stack);
  llvm::Value *ovfNext = builder.CreateAdd(
      ovfPhi, llvm::ConstantInt::get(i64Type, 8), "ovf.next");
  llvm::Value *stackAddressPointer =
      builder.CreateIntToPtr(ovfPhi, ptrType, "stack.addr.ptr");
  llvm::LoadInst *stackLoad =
      builder.CreateLoad(i64Type, stackAddressPointer, "stack.value");
  builder.CreateStore(stackLoad, sink);
  builder.CreateBr(latch);

  builder.SetInsertPoint(latch);
  auto *gpLatch = builder.CreatePHI(i32Type, 2, "gp.latch");
  auto *ovfLatch = builder.CreatePHI(i64Type, 2, "ovf.latch");
  gpLatch->addIncoming(gpNext, reg);
  gpLatch->addIncoming(gpPhi, stack);
  ovfLatch->addIncoming(ovfPhi, reg);
  ovfLatch->addIncoming(ovfNext, stack);
  gpPhi->addIncoming(gpLatch, latch);
  ovfPhi->addIncoming(ovfLatch, latch);
  builder.CreateStore(gpLatch, emitFramePointer(builder, frame, 96));
  builder.CreateStore(ovfLatch, emitFramePointer(builder, frame, 104));
  if (escapeOverflow) {
    builder.CreateStore(ovfPhi, escape);
  }
  builder.CreateBr(header);

  return PromotedVaArgFixture{function, frame, rsp};
}

bool testRegisterPromotedVaArgLoopTailDuplicatedFoldsToVaArg() {
  llvm::LLVMContext context;
  llvm::Module module("register-promoted-vaarg-tail-duplicated", context);
  PromotedVaArgFixture fixture = buildPromotedVaArgTailDuplicated(
      module, "promoted_tail_duplicated", /*escapeOverflow=*/false);
  uint64_t folded =
      notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  bool rspLoadRemains = false;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (load->getPointerOperand()->stripPointerCasts() == fixture.Rsp) {
        rspLoadRemains = true;
      }
    }
  }
  return expect(folded == 2,
                "tail-duplicated register va_args were not folded") &&
         expect(vaArgs == 2,
                "tail-duplicated register va_args did not become two va_arg") &&
         expect(!frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                        120),
                "tail-duplicated writeback stores survived") &&
         expect(!rspLoadRemains,
                "tail-duplicated RSP read is not dead") &&
         verifyOk(module,
                  "module failed verifier after tail-duplicated va_arg fold");
}

bool testRegisterPromotedVaArgLoopWithEscapedOverflowIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("register-promoted-vaarg-escaped-overflow", context);
  PromotedVaArgFixture fixture = buildPromotedVaArgTailDuplicated(
      module, "promoted_escaped_overflow", /*escapeOverflow=*/true);
  uint64_t folded =
      notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
  }
  return expect(folded == 0,
                "escaped overflow PHI was not conservatively rejected") &&
         expect(vaArgs == 0,
                "escaped overflow PHI was partially rewritten") &&
         expect(frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                       120),
                "escaped overflow case lost its writeback stores") &&
         verifyOk(module,
                  "module failed verifier after escaped overflow rejection");
}

// O2/echo bb_5075 形状（Shape B2）：reg/stack 两个分支各带一条条件跳转，
// 既在 latch 汇合继续循环，也在出口汇合直接带出 gpNext/ovfNext；出口 PHI
// 原样取 (gpPhi, gpNext) / (ovfPhi, ovfNext)，并承担延迟写回 store。
struct PromotedVaArgExitPhiFixture {
  PromotedVaArgFixture Base;
  llvm::Value *GpPhi = nullptr;
  llvm::Value *GpNext = nullptr;
  llvm::Value *OvfPhi = nullptr;
  llvm::Value *OvfNext = nullptr;
  llvm::PHINode *GpExit = nullptr;
  llvm::PHINode *OvfExit = nullptr;
  llvm::BasicBlock *Reg = nullptr;
  llvm::BasicBlock *Stack = nullptr;
};

PromotedVaArgExitPhiFixture buildPromotedVaArgExitPhiNext(
    llvm::Module &module, llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".sink").str());
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, name, module);
  attachPromotedVarArgLayout(*function, /*fixedGp=*/4,
                             /*saveAreaOffset=*/224,
                             /*vaListOffset=*/96);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *reg =
      llvm::BasicBlock::Create(context, "reg", function);
  llvm::BasicBlock *stack =
      llvm::BasicBlock::Create(context, "stack", function);
  llvm::BasicBlock *latch =
      llvm::BasicBlock::Create(context, "latch", function);
  llvm::BasicBlock *exitJoin =
      llvm::BasicBlock::Create(context, "exit.join", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  auto *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *saveInteger = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 224), i64Type, "save.int");
  llvm::Value *ovfInitial = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8), "ovf.initial");
  emitPromotedVaStart(module, builder,
                      emitFramePointer(builder, frame, 96));
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  auto *gpPhi = builder.CreatePHI(i32Type, 2, "gp.phi");
  auto *ovfPhi = builder.CreatePHI(i64Type, 2, "ovf.phi");
  gpPhi->addIncoming(llvm::ConstantInt::get(i32Type, 32), entry);
  ovfPhi->addIncoming(ovfInitial, entry);
  llvm::Value *limit = builder.CreateICmpULT(
      gpPhi, llvm::ConstantInt::get(i32Type, 48));
  builder.CreateCondBr(limit, reg, stack);

  builder.SetInsertPoint(reg);
  llvm::Value *gpNext = builder.CreateAdd(
      gpPhi, llvm::ConstantInt::get(i32Type, 8), "gp.next");
  llvm::Value *gpWide = builder.CreateZExt(gpPhi, i64Type, "gp.wide");
  llvm::Value *regAddress =
      builder.CreateAdd(saveInteger, gpWide, "reg.addr");
  llvm::Value *regPointer =
      builder.CreateIntToPtr(regAddress, ptrType, "reg.addr.ptr");
  llvm::LoadInst *regLoad =
      builder.CreateLoad(i64Type, regPointer, "reg.value");
  builder.CreateStore(regLoad, sink);
  llvm::Value *regFinished = builder.CreateICmpEQ(
      regLoad, llvm::ConstantInt::get(i64Type, 0), "reg.finished");
  builder.CreateCondBr(regFinished, exitJoin, latch);

  builder.SetInsertPoint(stack);
  llvm::Value *ovfNext = builder.CreateAdd(
      ovfPhi, llvm::ConstantInt::get(i64Type, 8), "ovf.next");
  llvm::Value *stackPointer =
      builder.CreateIntToPtr(ovfPhi, ptrType, "stack.addr.ptr");
  llvm::LoadInst *stackLoad =
      builder.CreateLoad(i64Type, stackPointer, "stack.value");
  builder.CreateStore(stackLoad, sink);
  llvm::Value *stackFinished = builder.CreateICmpEQ(
      stackLoad, llvm::ConstantInt::get(i64Type, 0), "stack.finished");
  builder.CreateCondBr(stackFinished, exitJoin, latch);

  builder.SetInsertPoint(latch);
  auto *gpLatch = builder.CreatePHI(i32Type, 2, "gp.latch");
  auto *ovfLatch = builder.CreatePHI(i64Type, 2, "ovf.latch");
  gpLatch->addIncoming(gpNext, reg);
  gpLatch->addIncoming(gpPhi, stack);
  ovfLatch->addIncoming(ovfPhi, reg);
  ovfLatch->addIncoming(ovfNext, stack);
  gpPhi->addIncoming(gpLatch, latch);
  ovfPhi->addIncoming(ovfLatch, latch);
  builder.CreateBr(header);

  builder.SetInsertPoint(exitJoin);
  auto *gpExit = builder.CreatePHI(i32Type, 2, "gp.exit");
  auto *ovfExit = builder.CreatePHI(i64Type, 2, "ovf.exit");
  gpExit->addIncoming(gpNext, reg);
  gpExit->addIncoming(gpPhi, stack);
  ovfExit->addIncoming(ovfPhi, reg);
  ovfExit->addIncoming(ovfNext, stack);
  builder.CreateStore(gpExit, emitFramePointer(builder, frame, 96));
  builder.CreateStore(ovfExit, emitFramePointer(builder, frame, 104));
  builder.CreateBr(exit);

  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  return PromotedVaArgExitPhiFixture{
      PromotedVaArgFixture{function, frame, rsp}, gpPhi, gpNext, ovfPhi,
      ovfNext, gpExit, ovfExit, reg, stack};
}

bool testRegisterPromotedVaArgLoopExitPhiNextFoldsToVaArg() {
  llvm::LLVMContext context;
  llvm::Module module("register-promoted-vaarg-exit-phi-next", context);
  PromotedVaArgExitPhiFixture fixture =
      buildPromotedVaArgExitPhiNext(module, "promoted_exit_phi_next");
  auto incomingForBlock = [](llvm::PHINode *phi,
                             llvm::BasicBlock *block) -> llvm::Value * {
    if (phi == nullptr) {
      return nullptr;
    }
    for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
      if (phi->getIncomingBlock(index) == block) {
        return phi->getIncomingValue(index);
      }
    }
    return nullptr;
  };
  const bool exitPhiShape =
      incomingForBlock(fixture.GpExit, fixture.Reg) == fixture.GpNext &&
      incomingForBlock(fixture.GpExit, fixture.Stack) == fixture.GpPhi &&
      incomingForBlock(fixture.OvfExit, fixture.Reg) == fixture.OvfPhi &&
      incomingForBlock(fixture.OvfExit, fixture.Stack) == fixture.OvfNext;
  uint64_t folded = notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  bool rspLoadRemains = false;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Base.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (load->getPointerOperand()->stripPointerCasts() == fixture.Base.Rsp) {
        rspLoadRemains = true;
      }
    }
  }
  return expect(exitPhiShape,
                "exit PHI no longer merges (gpPhi,gpNext)/(ovfPhi,ovfNext)") &&
         expect(folded == 2,
                "exit-PHI-next register va_args were not folded") &&
         expect(vaArgs == 2,
                "exit-PHI-next loop did not produce two va_arg") &&
         expect(!frameRangeStoreRemains(*fixture.Base.Function,
                                        fixture.Base.Frame, 96, 120),
                "exit-PHI-next delayed writeback stores survived") &&
         expect(!rspLoadRemains,
                "exit-PHI-next RSP read is not dead") &&
         verifyOk(module,
                  "module failed verifier after exit-PHI-next va_arg fold");
}

struct UnrolledOverflowFixture {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  llvm::GlobalVariable *Rsp = nullptr;
};

UnrolledOverflowFixture buildUnrolledOverflowChain(
    llvm::Module &module, llvm::StringRef name, bool extraUnmatchedLoad) {
  llvm::LLVMContext &context = module.getContext();
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".sink").str());
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, name, module);
  attachPromotedVarArgLayout(*function, /*fixedGp=*/4,
                             /*saveAreaOffset=*/224,
                             /*vaListOffset=*/96);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *gp1 =
      llvm::BasicBlock::Create(context, "gp1", function);
  llvm::BasicBlock *chain0 =
      llvm::BasicBlock::Create(context, "chain0", function);
  llvm::BasicBlock *chain1 =
      llvm::BasicBlock::Create(context, "chain1", function);
  llvm::BasicBlock *chain2 =
      llvm::BasicBlock::Create(context, "chain2", function);
  llvm::BasicBlock *extra =
      extraUnmatchedLoad
          ? llvm::BasicBlock::Create(context, "extra", function)
          : nullptr;
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  auto *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "RSP.entry");
  emitPromotedVaStart(module, builder,
                      emitFramePointer(builder, frame, 96));
  llvm::Value *gpArg0 =
      builder.CreateVAArg(emitFramePointer(builder, frame, 96), i64Type,
                          "gp.arg0");
  builder.CreateStore(gpArg0, sink);
  builder.CreateBr(gp1);

  builder.SetInsertPoint(gp1);
  llvm::Value *gpArg1 =
      builder.CreateVAArg(emitFramePointer(builder, frame, 96), i64Type,
                          "gp.arg1");
  builder.CreateStore(gpArg1, sink);
  builder.CreateBr(chain0);

  auto emitStep = [&](llvm::BasicBlock *block, uint64_t loadOffset,
                      uint64_t storeOffset) {
    builder.SetInsertPoint(block);
    llvm::Value *next = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, storeOffset),
        "ovf.next");
    builder.CreateStore(next, emitFramePointer(builder, frame, 104));
    llvm::Value *address = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, loadOffset),
        "ovf.load.addr");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "ovf.load.ptr");
    llvm::LoadInst *value =
        builder.CreateLoad(i64Type, pointer, "ovf.value");
    builder.CreateStore(value, sink);
  };

  emitStep(chain0, 8, 16);
  builder.CreateBr(chain1);
  emitStep(chain1, 16, 24);
  builder.CreateBr(chain2);
  emitStep(chain2, 24, 32);
  if (extraUnmatchedLoad) {
    builder.CreateBr(extra);
    builder.SetInsertPoint(extra);
    llvm::Value *address = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, 24),
        "extra.load.addr");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "extra.load.ptr");
    llvm::LoadInst *value =
        builder.CreateLoad(i64Type, pointer, "extra.value");
    builder.CreateStore(value, sink);
    builder.CreateBr(exit);
  } else {
    builder.CreateBr(exit);
  }

  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();
  (void)i32Type;
  return UnrolledOverflowFixture{function, frame, rsp};
}

UnrolledOverflowFixture buildPeeledOverflowChain(
    llvm::Module &module, llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".sink").str());
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, name, module);
  attachPromotedVarArgLayout(*function, /*fixedGp=*/6,
                             /*saveAreaOffset=*/224,
                             /*vaListOffset=*/96);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *chain1 =
      llvm::BasicBlock::Create(context, "chain1", function);
  llvm::BasicBlock *chain2 =
      llvm::BasicBlock::Create(context, "chain2", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  auto *frame = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 400), nullptr,
      "frame");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "RSP.entry");
  // va_start 之后会被上移到第一条剥离 load 之前；它的 ap 指针必须在
  // 该 load 之前就定义好（真实 IR 里帧指针 GEP 也在入口块顶部）。
  llvm::Value *vaListPointer = emitFramePointer(builder, frame, 96);
  llvm::Value *firstAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 16), "first.addr");
  llvm::Value *firstPointer =
      builder.CreateIntToPtr(firstAddress, ptrType, "first.ptr");
  llvm::LoadInst *firstValue =
      builder.CreateLoad(i64Type, firstPointer, "first.value");
  builder.CreateStore(firstValue, sink);
  emitPromotedVaStart(module, builder, vaListPointer);
  builder.CreateBr(chain1);

  auto emitStep = [&](llvm::BasicBlock *block, uint64_t loadOffset,
                      uint64_t storeOffset) {
    builder.SetInsertPoint(block);
    llvm::Value *next = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, storeOffset),
        "ovf.next");
    builder.CreateStore(next, emitFramePointer(builder, frame, 104));
    llvm::Value *address = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, loadOffset),
        "ovf.load.addr");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "ovf.load.ptr");
    llvm::LoadInst *value =
        builder.CreateLoad(i64Type, pointer, "ovf.value");
    builder.CreateStore(value, sink);
  };

  emitStep(chain1, 24, 32);
  builder.CreateBr(chain2);
  emitStep(chain2, 32, 40);
  builder.CreateBr(exit);

  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();
  return UnrolledOverflowFixture{function, frame, rsp};
}

bool testUnrolledOverflowVaArgChainFoldsToVaArg() {
  llvm::LLVMContext context;
  llvm::Module module("unrolled-overflow-vaarg-chain", context);
  UnrolledOverflowFixture fixture = buildUnrolledOverflowChain(
      module, "unrolled_overflow_chain", /*extraUnmatchedLoad=*/false);
  uint64_t folded =
      notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
  }
  return expect(folded == 3,
                "unrolled overflow va_arg chain was not folded") &&
         expect(vaArgs == 5,
                "unrolled overflow chain did not produce all va_args") &&
         expect(!frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                        120),
                "unrolled overflow chain writeback stores survived") &&
         verifyOk(module,
                  "module failed verifier after unrolled overflow fold");
}

bool testUnrolledOverflowVaArgChainPeeledStep0FoldsToVaArg() {
  llvm::LLVMContext context;
  llvm::Module module("unrolled-overflow-vaarg-peeled", context);
  UnrolledOverflowFixture fixture = buildPeeledOverflowChain(
      module, "unrolled_overflow_peeled");
  uint64_t folded =
      notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  unsigned vaStartIndex = 0;
  unsigned firstVaArgIndex = 0;
  bool sawVaStart = false;
  bool sawVaArg = false;
  unsigned index = 0;
  for (llvm::Instruction &instruction : fixture.Function->getEntryBlock()) {
    if (notdec::bin2llvm::isNativeVarArgFunction(*fixture.Function) &&
        llvm::isa<llvm::VAArgInst>(instruction) && !sawVaArg) {
      firstVaArgIndex = index;
      sawVaArg = true;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName().starts_with(
              "llvm.va_start")) {
        vaStartIndex = index;
        sawVaStart = true;
      }
    }
    ++index;
  }
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
  }
  return expect(folded == 3,
                "peeled overflow va_arg chain was not folded") &&
         expect(vaArgs == 3,
                "peeled overflow chain did not produce all va_args") &&
         expect(countVaStartCalls(*fixture.Function) == 1 && sawVaStart &&
                    sawVaArg && vaStartIndex < firstVaArgIndex,
                "va_start was not moved before the peeled step") &&
         expect(!frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                        120),
                "peeled overflow chain writeback stores survived") &&
         verifyOk(module,
                  "module failed verifier after peeled overflow fold");
}

bool testUnrolledOverflowVaArgChainWithUnmatchedStackLoadIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("unrolled-overflow-vaarg-unmatched", context);
  UnrolledOverflowFixture fixture = buildUnrolledOverflowChain(
      module, "unrolled_overflow_unmatched", /*extraUnmatchedLoad=*/true);
  uint64_t folded =
      notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
  }
  return expect(folded == 0,
                "unmatched overflow stack load was not conservatively rejected") &&
         expect(vaArgs == 2,
                "unmatched overflow stack load was partially rewritten") &&
         expect(frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                       120),
                "unmatched overflow case lost its writeback stores") &&
         verifyOk(module,
                  "module failed verifier after unmatched overflow rejection");
}

PromotedVaArgFixture buildPromotedVaArgReloadedSaveArea(
    llvm::Module &module, llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".sink").str());
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::ExternalLinkage, name, module);
  attachPromotedVarArgLayout(*function, /*fixedGp=*/6,
                             /*saveAreaOffset=*/224,
                             /*vaListOffset=*/96);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *reg =
      llvm::BasicBlock::Create(context, "reg", function);
  llvm::BasicBlock *stack =
      llvm::BasicBlock::Create(context, "stack", function);
  llvm::BasicBlock *join =
      llvm::BasicBlock::Create(context, "join", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  auto *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 400), nullptr, "frame");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *ovfInitial = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 16), "ovf.initial");
  emitPromotedVaStart(module, builder,
                      emitFramePointer(builder, frame, 96));
  llvm::LoadInst *regSaveLoad = builder.CreateLoad(
      i64Type, emitFramePointer(builder, frame, 112), "reg.save");
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  auto *gpPhi = builder.CreatePHI(i32Type, 2, "gp.phi");
  auto *ovfPhi = builder.CreatePHI(i64Type, 2, "ovf.phi");
  gpPhi->addIncoming(llvm::ConstantInt::get(i32Type, 48), entry);
  ovfPhi->addIncoming(ovfInitial, entry);
  llvm::Value *limit = builder.CreateICmpUGT(
      gpPhi, llvm::ConstantInt::get(i32Type, 47));
  builder.CreateCondBr(limit, stack, reg);

  builder.SetInsertPoint(reg);
  llvm::Value *gpNext = builder.CreateAdd(
      gpPhi, llvm::ConstantInt::get(i32Type, 8), "gp.next");
  llvm::Value *gpWide = builder.CreateZExt(gpPhi, i64Type, "gp.wide");
  llvm::Value *regAddress =
      builder.CreateAdd(regSaveLoad, gpWide, "reg.addr");
  llvm::Value *regLow =
      builder.CreateTrunc(regAddress, i32Type, "reg.low");
  llvm::Value *regHighShift = builder.CreateLShr(
      regAddress, llvm::ConstantInt::get(i64Type, 32), "reg.high.shift");
  llvm::Value *regHigh =
      builder.CreateTrunc(regHighShift, i32Type, "reg.high");
  builder.CreateBr(join);

  builder.SetInsertPoint(stack);
  llvm::Value *ovfNext = builder.CreateAdd(
      ovfPhi, llvm::ConstantInt::get(i64Type, 8), "ovf.next");
  llvm::Value *stackLow =
      builder.CreateTrunc(ovfPhi, i32Type, "stack.low");
  llvm::Value *stackHighShift = builder.CreateLShr(
      ovfPhi, llvm::ConstantInt::get(i64Type, 32), "stack.high.shift");
  llvm::Value *stackHigh =
      builder.CreateTrunc(stackHighShift, i32Type, "stack.high");
  builder.CreateBr(join);

  builder.SetInsertPoint(join);
  auto *addressLow = builder.CreatePHI(i32Type, 2, "address.low");
  auto *addressHigh = builder.CreatePHI(i32Type, 2, "address.high");
  auto *gpLatch = builder.CreatePHI(i32Type, 2, "gp.latch");
  auto *ovfLatch = builder.CreatePHI(i64Type, 2, "ovf.latch");
  addressLow->addIncoming(regLow, reg);
  addressLow->addIncoming(stackLow, stack);
  addressHigh->addIncoming(regHigh, reg);
  addressHigh->addIncoming(stackHigh, stack);
  gpLatch->addIncoming(gpNext, reg);
  gpLatch->addIncoming(gpPhi, stack);
  ovfLatch->addIncoming(ovfPhi, reg);
  ovfLatch->addIncoming(ovfNext, stack);
  llvm::Value *wideLow =
      builder.CreateZExt(addressLow, i64Type, "address.low.wide");
  llvm::Value *wideHigh =
      builder.CreateZExt(addressHigh, i64Type, "address.high.wide");
  llvm::Value *shiftedHigh = builder.CreateShl(
      wideHigh, llvm::ConstantInt::get(i64Type, 32),
      "address.high.shift");
  llvm::Value *address =
      builder.CreateOr(wideLow, shiftedHigh, "address");
  if (auto *disjoint =
          llvm::dyn_cast<llvm::PossiblyDisjointInst>(address)) {
    disjoint->setIsDisjoint(true);
  }
  llvm::Value *addressPointer =
      builder.CreateIntToPtr(address, ptrType, "address.ptr");
  llvm::LoadInst *value =
      builder.CreateLoad(i64Type, addressPointer, "va.value");
  builder.CreateStore(value, sink);
  gpPhi->addIncoming(gpLatch, join);
  ovfPhi->addIncoming(ovfLatch, join);
  llvm::Value *finished = builder.CreateICmpEQ(
      value, llvm::ConstantInt::get(i64Type, 0), "finished");
  builder.CreateCondBr(finished, exit, header);

  builder.SetInsertPoint(exit);
  builder.CreateStore(gpLatch, emitFramePointer(builder, frame, 96));
  builder.CreateStore(ovfLatch, emitFramePointer(builder, frame, 104));
  builder.CreateRetVoid();

  return PromotedVaArgFixture{function, frame, rsp};
}

bool testRegisterPromotedVaArgLoopReloadsRegSaveAreaFromVaList() {
  llvm::LLVMContext context;
  llvm::Module module("register-promoted-vaarg-reload-save-area", context);
  PromotedVaArgFixture fixture = buildPromotedVaArgReloadedSaveArea(
      module, "promoted_reload_save_area");
  uint64_t folded = notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  bool rspLoadRemains = false;
  bool regSaveLoadRemains = false;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr) {
      continue;
    }
    if (load->getPointerOperand()->stripPointerCasts() == fixture.Rsp) {
      rspLoadRemains = true;
    }
    auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
        load->getPointerOperand()->stripPointerCasts());
    if (gep == nullptr || gep->getNumOperands() != 2 ||
        gep->getPointerOperand()->stripPointerCasts() != fixture.Frame) {
      continue;
    }
    auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == 112) {
      regSaveLoadRemains = true;
    }
  }
  return expect(folded == 1,
                "va_list+16 reg_save_area reload was not folded") &&
         expect(vaArgs == 1,
                "reg_save_area reload did not produce one va_arg") &&
         expect(!rspLoadRemains,
                "reg_save_area reload left the RSP read alive") &&
         expect(!regSaveLoadRemains,
                "reg_save_area reload load survived the fold") &&
         expect(!frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                        120),
                "reg_save_area reload writeback stores survived") &&
         verifyOk(module,
                  "module failed verifier after reg_save_area reload fold");
}

PromotedVaArgFixture buildPromotedVaArgSplitCounters(
    llvm::Module &module, llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::Type::getIntNTy(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (name + ".sink").str());
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, name, module);
  attachPromotedVarArgLayout(*function, /*fixedGp=*/4,
                             /*saveAreaOffset=*/224,
                             /*vaListOffset=*/96);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *reg =
      llvm::BasicBlock::Create(context, "reg", function);
  llvm::BasicBlock *stack =
      llvm::BasicBlock::Create(context, "stack", function);
  llvm::BasicBlock *join =
      llvm::BasicBlock::Create(context, "join", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  auto *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 400), nullptr, "frame");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *ovfInitial = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8), "ovf.initial");
  llvm::Value *saveInteger = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 224), i64Type, "save.int");
  emitPromotedVaStart(module, builder,
                      emitFramePointer(builder, frame, 96));
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  auto *gp8 = builder.CreatePHI(i8Type, 2, "gp.8");
  auto *gp24 = builder.CreatePHI(i24Type, 2, "gp.24");
  auto *ovf8 = builder.CreatePHI(i8Type, 2, "ovf.8");
  auto *ovf24 = builder.CreatePHI(i24Type, 2, "ovf.24");
  auto *ovf32 = builder.CreatePHI(i32Type, 2, "ovf.32");
  gp8->addIncoming(llvm::ConstantInt::get(i8Type, 32), entry);
  gp24->addIncoming(llvm::ConstantInt::get(i24Type, 0), entry);
  llvm::Value *initialOvf8 =
      builder.CreateTrunc(ovfInitial, i8Type, "ovf.init.8");
  llvm::Value *initialOvf24Shift = builder.CreateLShr(
      ovfInitial, llvm::ConstantInt::get(i64Type, 8), "ovf.init.shr.8");
  llvm::Value *initialOvf24 =
      builder.CreateTrunc(initialOvf24Shift, i24Type, "ovf.init.24");
  llvm::Value *initialOvf32Shift = builder.CreateLShr(
      ovfInitial, llvm::ConstantInt::get(i64Type, 32), "ovf.init.shr.32");
  llvm::Value *initialOvf32 =
      builder.CreateTrunc(initialOvf32Shift, i32Type, "ovf.init.32");
  ovf8->addIncoming(initialOvf8, entry);
  ovf24->addIncoming(initialOvf24, entry);
  ovf32->addIncoming(initialOvf32, entry);
  llvm::Value *gpWide24 = builder.CreateZExt(gp24, i32Type, "gp.24.wide");
  llvm::Value *gpShift24 = builder.CreateShl(
      gpWide24, llvm::ConstantInt::get(i32Type, 8), "gp.24.shift");
  llvm::Value *gpWide8 = builder.CreateZExt(gp8, i32Type, "gp.8.wide");
  llvm::Value *gpHeader = builder.CreateOr(
      gpShift24, gpWide8, "gp.header");
  llvm::Value *limit = builder.CreateICmpUGT(
      gpHeader, llvm::ConstantInt::get(i32Type, 47));
  builder.CreateCondBr(limit, stack, reg);

  builder.SetInsertPoint(reg);
  llvm::Value *gpRegWide24 =
      builder.CreateZExt(gp24, i32Type, "gp.reg.24.wide");
  llvm::Value *gpRegShift24 = builder.CreateShl(
      gpRegWide24, llvm::ConstantInt::get(i32Type, 8),
      "gp.reg.24.shift");
  llvm::Value *gpRegWide8 =
      builder.CreateZExt(gp8, i32Type, "gp.reg.8.wide");
  llvm::Value *gpReg = builder.CreateOr(
      gpRegShift24, gpRegWide8, "gp.reg");
  llvm::Value *gpNext = builder.CreateAdd(
      gpReg, llvm::ConstantInt::get(i32Type, 8), "gp.next");
  llvm::Value *gpNext8 =
      builder.CreateTrunc(gpNext, i8Type, "gp.next.8");
  llvm::Value *gpNext24Shift = builder.CreateLShr(
      gpNext, llvm::ConstantInt::get(i32Type, 8), "gp.next.shr.8");
  llvm::Value *gpNext24 =
      builder.CreateTrunc(gpNext24Shift, i24Type, "gp.next.24");
  llvm::Value *gpRegWide = builder.CreateZExt(
      gpReg, i64Type, "gp.reg.wide");
  llvm::Value *regAddress =
      builder.CreateAdd(saveInteger, gpRegWide, "reg.addr");
  llvm::Value *regLow =
      builder.CreateTrunc(regAddress, i32Type, "reg.low");
  llvm::Value *regHighShift = builder.CreateLShr(
      regAddress, llvm::ConstantInt::get(i64Type, 32), "reg.high.shift");
  llvm::Value *regHigh =
      builder.CreateTrunc(regHighShift, i32Type, "reg.high");
  builder.CreateBr(join);

  builder.SetInsertPoint(stack);
  llvm::Value *ovfLowWide24 = builder.CreateZExt(
      ovf24, i64Type, "ovf.low.24.wide");
  llvm::Value *ovfLowShift24 = builder.CreateShl(
      ovfLowWide24, llvm::ConstantInt::get(i64Type, 8),
      "ovf.low.24.shift");
  llvm::Value *ovfLowWide8 = builder.CreateZExt(
      ovf8, i64Type, "ovf.low.8.wide");
  llvm::Value *ovfLowWide = builder.CreateOr(
      ovfLowShift24, ovfLowWide8, "ovf.low.wide");
  llvm::Value *ovfWide32 = builder.CreateZExt(
      ovf32, i64Type, "ovf.32.wide");
  llvm::Value *ovfShift32 = builder.CreateShl(
      ovfWide32, llvm::ConstantInt::get(i64Type, 32), "ovf.32.shift");
  llvm::Value *ovfFull = builder.CreateOr(
      ovfLowWide, ovfShift32, "ovf.full");
  llvm::Value *ovfNext = builder.CreateAdd(
      ovfFull, llvm::ConstantInt::get(i64Type, 8), "ovf.next");
  llvm::Value *ovfNext8 =
      builder.CreateTrunc(ovfNext, i8Type, "ovf.next.8");
  llvm::Value *ovfNext24Shift = builder.CreateLShr(
      ovfNext, llvm::ConstantInt::get(i64Type, 8), "ovf.next.shr.8");
  llvm::Value *ovfNext24 =
      builder.CreateTrunc(ovfNext24Shift, i24Type, "ovf.next.24");
  llvm::Value *ovfNext32Shift = builder.CreateLShr(
      ovfNext, llvm::ConstantInt::get(i64Type, 32), "ovf.next.shr.32");
  llvm::Value *ovfNext32 =
      builder.CreateTrunc(ovfNext32Shift, i32Type, "ovf.next.32");
  llvm::Value *ovfLow =
      builder.CreateTrunc(ovfLowWide, i32Type, "ovf.low");
  builder.CreateBr(join);

  builder.SetInsertPoint(join);
  auto *addressLow = builder.CreatePHI(i32Type, 2, "address.low");
  auto *addressHigh = builder.CreatePHI(i32Type, 2, "address.high");
  auto *gpLatch8 = builder.CreatePHI(i8Type, 2, "gp.latch.8");
  auto *gpLatch24 = builder.CreatePHI(i24Type, 2, "gp.latch.24");
  auto *ovfLatch8 = builder.CreatePHI(i8Type, 2, "ovf.latch.8");
  auto *ovfLatch24 = builder.CreatePHI(i24Type, 2, "ovf.latch.24");
  auto *ovfLatch32 = builder.CreatePHI(i32Type, 2, "ovf.latch.32");
  addressLow->addIncoming(regLow, reg);
  addressLow->addIncoming(ovfLow, stack);
  addressHigh->addIncoming(regHigh, reg);
  addressHigh->addIncoming(ovf32, stack);
  gpLatch8->addIncoming(gpNext8, reg);
  gpLatch8->addIncoming(gp8, stack);
  gpLatch24->addIncoming(gpNext24, reg);
  gpLatch24->addIncoming(gp24, stack);
  ovfLatch8->addIncoming(ovf8, reg);
  ovfLatch8->addIncoming(ovfNext8, stack);
  ovfLatch24->addIncoming(ovf24, reg);
  ovfLatch24->addIncoming(ovfNext24, stack);
  ovfLatch32->addIncoming(ovf32, reg);
  ovfLatch32->addIncoming(ovfNext32, stack);
  gp8->addIncoming(gpLatch8, join);
  gp24->addIncoming(gpLatch24, join);
  ovf8->addIncoming(ovfLatch8, join);
  ovf24->addIncoming(ovfLatch24, join);
  ovf32->addIncoming(ovfLatch32, join);
  llvm::Value *wideLow =
      builder.CreateZExt(addressLow, i64Type, "address.low.wide");
  llvm::Value *wideHigh =
      builder.CreateZExt(addressHigh, i64Type, "address.high.wide");
  llvm::Value *shiftedHigh = builder.CreateShl(
      wideHigh, llvm::ConstantInt::get(i64Type, 32),
      "address.high.shift");
  llvm::Value *address =
      builder.CreateOr(wideLow, shiftedHigh, "address");
  if (auto *disjoint =
          llvm::dyn_cast<llvm::PossiblyDisjointInst>(address)) {
    disjoint->setIsDisjoint(true);
  }
  llvm::Value *addressPointer =
      builder.CreateIntToPtr(address, ptrType, "address.ptr");
  llvm::LoadInst *value =
      builder.CreateLoad(i64Type, addressPointer, "va.value");
  builder.CreateStore(value, sink);
  llvm::Value *finished = builder.CreateICmpEQ(
      value, llvm::ConstantInt::get(i64Type, 0), "finished");
  builder.CreateCondBr(finished, exit, header);

  builder.SetInsertPoint(exit);
  llvm::Value *gpOut24 = builder.CreateZExt(
      gpLatch24, i32Type, "gp.out.24.wide");
  llvm::Value *gpOutShift = builder.CreateShl(
      gpOut24, llvm::ConstantInt::get(i32Type, 8), "gp.out.24.shift");
  llvm::Value *gpOut8 = builder.CreateZExt(
      gpLatch8, i32Type, "gp.out.8.wide");
  llvm::Value *gpOut =
      builder.CreateOr(gpOutShift, gpOut8, "gp.out");
  builder.CreateStore(gpOut, emitFramePointer(builder, frame, 96));
  llvm::Value *ovfOut24 = builder.CreateZExt(
      ovfLatch24, i64Type, "ovf.out.24.wide");
  llvm::Value *ovfOutShift24 = builder.CreateShl(
      ovfOut24, llvm::ConstantInt::get(i64Type, 8), "ovf.out.24.shift");
  llvm::Value *ovfOut8 = builder.CreateZExt(
      ovfLatch8, i64Type, "ovf.out.8.wide");
  llvm::Value *ovfOutLow =
      builder.CreateOr(ovfOutShift24, ovfOut8, "ovf.out.low");
  llvm::Value *ovfOut32 = builder.CreateZExt(
      ovfLatch32, i64Type, "ovf.out.32.wide");
  llvm::Value *ovfOutShift32 = builder.CreateShl(
      ovfOut32, llvm::ConstantInt::get(i64Type, 32), "ovf.out.32.shift");
  llvm::Value *ovfOut =
      builder.CreateOr(ovfOutLow, ovfOutShift32, "ovf.out");
  builder.CreateStore(ovfOut, emitFramePointer(builder, frame, 104));
  builder.CreateRetVoid();

  return PromotedVaArgFixture{function, frame, rsp};
}

bool testRegisterPromotedVaArgLoopWithSplitGpAndSplitOvfPhisFoldsToVaArg() {
  llvm::LLVMContext context;
  llvm::Module module("register-promoted-vaarg-split-counters", context);
  PromotedVaArgFixture fixture = buildPromotedVaArgSplitCounters(
      module, "promoted_split_counters");
  uint64_t folded = notdec::bin2llvm::foldManualVaArgSequences(module);
  unsigned vaArgs = 0;
  bool rspLoadRemains = false;
  for (llvm::Instruction &instruction :
       llvm::instructions(*fixture.Function)) {
    if (llvm::isa<llvm::VAArgInst>(instruction)) {
      ++vaArgs;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (load->getPointerOperand()->stripPointerCasts() == fixture.Rsp) {
        rspLoadRemains = true;
      }
    }
  }
  return expect(folded == 1,
                "split gp/ovf register-promoted loop was not folded") &&
         expect(vaArgs == 1,
                "split gp/ovf loop did not produce one va_arg") &&
         expect(!frameRangeStoreRemains(*fixture.Function, fixture.Frame, 96,
                                        120),
                "split gp/ovf writeback stores survived") &&
         expect(!rspLoadRemains,
                "split gp/ovf loop left the RSP read alive") &&
         verifyOk(module,
                  "module failed verifier after split gp/ovf va_arg fold");
}

void attachWin64TestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__win64_vararg_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;
  for (llvm::StringRef name : {"RCX", "RDX", "R8", "R9"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);
  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "RAX";
  abi.Effects.push_back(killed);
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

llvm::AllocaInst *findNamedAlloca(llvm::Function &function,
                                  llvm::StringRef name) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName() == name) {
      return alloca;
    }
  }
  return nullptr;
}

bool hasNativeFrameKeepUser(llvm::AllocaInst *alloca) {
  if (alloca == nullptr) {
    return false;
  }
  for (llvm::User *user : alloca->users()) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(user);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() ==
            "notdec.register.native_frame.keep") {
      return true;
    }
  }
  return false;
}

bool hasVarArgMetadataField(llvm::Function &function,
                            llvm::StringRef expected) {
  llvm::MDNode *node = function.getMetadata("notdec.vararg");
  if (node == nullptr) {
    return false;
  }
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text != nullptr && text->getString() == expected) {
      return true;
    }
  }
  return false;
}

llvm::CallInst *findCallTo(llvm::Function &function, llvm::StringRef name) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == name) {
      return call;
    }
  }
  return nullptr;
}

// Win64 O2 printf 形态：入口保存 RCX..R9 到 shadow space，va_start 地址
// RSP_entry+16 由当前 RSP 等价算出并传给 __stdio_common_vfprintf。
bool testWin64O2RegisterVaStartIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("win64-vararg-o2-register", context);
  module.setDataLayout("e-p:64:64");
  attachWin64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::Function *consumer = llvm::Function::Create(
      llvm::FunctionType::get(
          voidType, {i64Type, i64Type, i64Type, i64Type, i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "__stdio_common_vfprintf", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type}, true),
      llvm::GlobalValue::InternalLinkage, "win64_o2_printf", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspEntry = loadRegister(builder, rsp, "RSP", "RSP.entry");
  struct ArgSave {
    llvm::GlobalVariable *Register;
    int64_t Offset;
  };
  for (const ArgSave &save : {ArgSave{rcx, 8}, ArgSave{rdx, 16},
                              ArgSave{r8, 24}, ArgSave{r9, 32}}) {
    llvm::Value *addr = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, save.Offset),
        "shadow.addr");
    llvm::Value *ptr = builder.CreateIntToPtr(addr, ptrType, "shadow.ptr");
    llvm::Value *value =
        loadRegister(builder, save.Register, save.Register->getName().str(),
                     "saved");
    builder.CreateStore(value, ptr);
  }
  llvm::Value *fixedFormat =
      loadRegister(builder, rcx, "RCX", "fixed.format");
  llvm::Value *vaAddr = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 16), "va.start.addr");
  builder.CreateCall(
      consumer,
      {fixedFormat, llvm::ConstantInt::get(i64Type, 0),
       llvm::ConstantInt::get(i64Type, 0),
       llvm::ConstantInt::get(i64Type, 0), vaAddr});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  llvm::AllocaInst *shadow8 = findNamedAlloca(*function, "notdec_stack.shadow.8");
  llvm::AllocaInst *vaList = findNamedAlloca(*function, "notdec.va_list");
  llvm::CallInst *consumerCall = findCallTo(*function, "__stdio_common_vfprintf");
  bool vaArgIsPtrToInt = false;
  if (consumerCall != nullptr && consumerCall->arg_size() == 5) {
    vaArgIsPtrToInt =
        llvm::isa<llvm::PtrToIntInst>(consumerCall->getArgOperand(4));
  }
  return expect(summary.FunctionsDetected == 1,
                "Win64 O2 register va_start was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "Win64 O2 register va_start was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 1 &&
                    info->FixedFp == 0 && info->SavedRegisters == "RDX,R8,R9",
                "Win64 O2 register va_start recovered wrong info") &&
         expect(hasVarArgMetadataField(*function,
                                       "source=x86_64_win64_pattern"),
                "Win64 O2 register va_start metadata source missing") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*function) == 1,
                "Win64 O2 register va_start did not insert llvm.va_start") &&
         expect(shadow8 != nullptr && hasNativeFrameKeepUser(shadow8),
                "Win64 O2 fixed shadow slot was not localized") &&
         expect(vaList != nullptr, "Win64 va_list alloca missing") &&
         expect(vaArgIsPtrToInt,
                "Win64 O2 va_start call argument was not replaced") &&
         expect(!hasLoadFromRegister(*function, rsp),
                "Win64 O2 rewrite left an RSP register read") &&
         expect(!hasLoadFromRegister(*function, rdx) &&
                    !hasLoadFromRegister(*function, r8) &&
                    !hasLoadFromRegister(*function, r9),
                "Win64 O2 suffix register reads survived") &&
         verifyOk(module, "module failed verifier after Win64 O2 rewrite");
}

// Win64 Od printf 形态：va_start 地址先落局部帧槽再作为 arglist 传出，
// 固定参数 RCX 的 shadow 槽既被写也被读回。
bool testWin64OdStackVaStartIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("win64-vararg-od-stack", context);
  module.setDataLayout("e-p:64:64");
  attachWin64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::Function *consumer = llvm::Function::Create(
      llvm::FunctionType::get(
          voidType, {i64Type, i64Type, i64Type, i64Type, i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "__stdio_common_vfprintf", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type}, true),
      llvm::GlobalValue::InternalLinkage, "win64_od_printf", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *apSlot = builder.CreateAlloca(i64Type, nullptr, "ap_slot");
  apSlot->setAlignment(llvm::Align(8));
  llvm::Value *rspEntry = loadRegister(builder, rsp, "RSP", "RSP.entry");
  struct ArgSave {
    llvm::GlobalVariable *Register;
    int64_t Offset;
  };
  for (const ArgSave &save : {ArgSave{rcx, 8}, ArgSave{rdx, 16},
                              ArgSave{r8, 24}, ArgSave{r9, 32}}) {
    llvm::Value *addr = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, save.Offset),
        "shadow.addr");
    llvm::Value *ptr = builder.CreateIntToPtr(addr, ptrType, "shadow.ptr");
    llvm::Value *value =
        loadRegister(builder, save.Register, save.Register->getName().str(),
                     "saved");
    builder.CreateStore(value, ptr);
  }
  llvm::Value *vaAddr = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 16), "va.start.addr");
  builder.CreateStore(vaAddr, apSlot);
  llvm::Value *vaValue = builder.CreateLoad(i64Type, apSlot, "va.start.value");
  llvm::Value *fixedAddr = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8), "fixed.addr");
  llvm::Value *fixedPtr =
      builder.CreateIntToPtr(fixedAddr, ptrType, "fixed.ptr");
  llvm::Value *format = builder.CreateLoad(i64Type, fixedPtr, "fixed.format");
  builder.CreateCall(
      consumer,
      {format, llvm::ConstantInt::get(i64Type, 0),
       llvm::ConstantInt::get(i64Type, 0),
       llvm::ConstantInt::get(i64Type, 0), vaValue});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  llvm::AllocaInst *shadow8 = findNamedAlloca(*function, "notdec_stack.shadow.8");
  llvm::StoreInst *apStore = nullptr;
  bool shadowLoad = false;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand() == apSlot) {
        apStore = store;
      }
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (shadow8 != nullptr &&
          load->getPointerOperand()->stripPointerCasts() == shadow8) {
        shadowLoad = true;
      }
    }
  }
  bool apStoresVaListInt =
      apStore != nullptr && llvm::isa<llvm::PtrToIntInst>(apStore->getValueOperand());
  return expect(summary.FunctionsDetected == 1,
                "Win64 Od stack va_start was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "Win64 Od stack va_start was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 1 &&
                    info->SavedRegisters == "RDX,R8,R9",
                "Win64 Od stack va_start recovered wrong info") &&
         expect(countVaStartCalls(*function) == 1,
                "Win64 Od stack va_start did not insert llvm.va_start") &&
         expect(shadow8 != nullptr && hasNativeFrameKeepUser(shadow8) &&
                    shadowLoad,
                "Win64 Od fixed shadow slot load/store was not localized") &&
         expect(apStoresVaListInt,
                "Win64 Od va_start address store was not replaced") &&
         expect(!hasLoadFromRegister(*function, rsp) &&
                    !hasLoadFromRegister(*function, rdx) &&
                    !hasLoadFromRegister(*function, r8) &&
                    !hasLoadFromRegister(*function, r9),
                "Win64 Od rewrite left a register read") &&
         verifyOk(module, "module failed verifier after Win64 Od rewrite");
}

// Win64 fprintf 形态：2 个固定参数，保存 RDX/R8/R9，va_start=RSP_entry+24。
bool testWin64FprintfVaStartIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("win64-vararg-fprintf", context);
  module.setDataLayout("e-p:64:64");
  attachWin64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::Function *consumer = llvm::Function::Create(
      llvm::FunctionType::get(
          voidType, {i64Type, i64Type, i64Type, i64Type, i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "__stdio_common_vfprintf", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type, i64Type}, true),
      llvm::GlobalValue::InternalLinkage, "win64_fprintf", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspEntry = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *stream = loadRegister(builder, rcx, "RCX", "fixed.stream");
  llvm::Value *formatValue = loadRegister(builder, rdx, "RDX", "fixed.format");
  llvm::Value *formatAddr = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 16), "format.addr");
  builder.CreateStore(
      formatValue, builder.CreateIntToPtr(formatAddr, ptrType, "format.ptr"));
  struct ArgSave {
    llvm::GlobalVariable *Register;
    int64_t Offset;
  };
  for (const ArgSave &save : {ArgSave{r8, 24}, ArgSave{r9, 32}}) {
    llvm::Value *addr = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, save.Offset),
        "shadow.addr");
    llvm::Value *ptr = builder.CreateIntToPtr(addr, ptrType, "shadow.ptr");
    llvm::Value *value =
        loadRegister(builder, save.Register, save.Register->getName().str(),
                     "saved");
    builder.CreateStore(value, ptr);
  }
  llvm::Value *vaAddr = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 24), "va.start.addr");
  builder.CreateCall(
      consumer,
      {stream, formatValue, llvm::ConstantInt::get(i64Type, 0),
       llvm::ConstantInt::get(i64Type, 0), vaAddr});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  llvm::AllocaInst *shadow8 = findNamedAlloca(*function, "notdec_stack.shadow.8");
  llvm::AllocaInst *shadow16 =
      findNamedAlloca(*function, "notdec_stack.shadow.16");
  llvm::CallInst *consumerCall = findCallTo(*function, "__stdio_common_vfprintf");
  bool vaArgIsPtrToInt =
      consumerCall != nullptr && consumerCall->arg_size() == 5 &&
      llvm::isa<llvm::PtrToIntInst>(consumerCall->getArgOperand(4));
  return expect(summary.FunctionsDetected == 1,
                "Win64 fprintf va_start was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "Win64 fprintf va_start was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 2 &&
                    info->SavedRegisters == "R8,R9",
                "Win64 fprintf va_start recovered wrong info") &&
         expect(countVaStartCalls(*function) == 1,
                "Win64 fprintf va_start did not insert llvm.va_start") &&
         expect(shadow16 != nullptr && hasNativeFrameKeepUser(shadow16) &&
                    shadow8 == nullptr,
                "Win64 fprintf fixed shadow slot localization wrong") &&
         expect(vaArgIsPtrToInt,
                "Win64 fprintf va_start argument was not replaced") &&
         expect(!hasLoadFromRegister(*function, rsp) &&
                    !hasLoadFromRegister(*function, r8) &&
                    !hasLoadFromRegister(*function, r9),
                "Win64 fprintf rewrite left a register read") &&
         verifyOk(module, "module failed verifier after Win64 fprintf rewrite");
}

// 负例：普通 Win64 函数保存 RCX/RDX 并直接从 shadow space 读回。
bool testWin64OrdinaryShadowReadbackIsNotVarArg() {
  llvm::LLVMContext context;
  llvm::Module module("win64-vararg-negative-shadow-readback", context);
  module.setDataLayout("e-p:64:64");
  attachWin64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type, i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "ordinary_shadow_sink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "win64_shadow_readback", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspEntry = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *addr8 = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8), "addr8");
  llvm::Value *addr16 = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 16), "addr16");
  builder.CreateStore(loadRegister(builder, rcx, "RCX", "saved.rcx"),
                      builder.CreateIntToPtr(addr8, ptrType));
  builder.CreateStore(loadRegister(builder, rdx, "RDX", "saved.rdx"),
                      builder.CreateIntToPtr(addr16, ptrType));
  llvm::Value *loadedRcx = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(addr8, ptrType), "read.rcx");
  llvm::Value *loadedRdx = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(addr16, ptrType), "read.rdx");
  builder.CreateCall(sink, {loadedRcx, loadedRdx});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "ordinary Win64 shadow readback was detected as vararg") &&
         expect(summary.FunctionsRewritten == 0,
                "ordinary Win64 shadow readback was rewritten") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*function),
                "ordinary Win64 shadow readback got vararg metadata") &&
         expect(countVaStartCalls(*function) == 0,
                "ordinary Win64 shadow readback inserted va_start") &&
         expect(hasLoadFromRegister(*function, rsp),
                "ordinary Win64 shadow readback unexpectedly changed") &&
         verifyOk(module,
                  "module failed verifier after Win64 shadow readback test");
}

// 负例：普通 4 参函数保存 R9 到 [RSP+32] 并把 &[RSP+32] 传给非 v*printf。
bool testWin64OrdinaryArg4AddressIsNotVarArg() {
  llvm::LLVMContext context;
  llvm::Module module("win64-vararg-negative-arg4", context);
  module.setDataLayout("e-p:64:64");
  attachWin64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "ordinary_arg4_sink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "win64_arg4_address", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspEntry = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *arg4Addr = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 32), "arg4.addr");
  builder.CreateStore(loadRegister(builder, r9, "R9", "saved.r9"),
                      builder.CreateIntToPtr(arg4Addr, ptrType));
  builder.CreateCall(sink, {arg4Addr});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "ordinary Win64 arg4 address was detected as vararg") &&
         expect(summary.FunctionsRewritten == 0,
                "ordinary Win64 arg4 address was rewritten") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*function),
                "ordinary Win64 arg4 address got vararg metadata") &&
         expect(countVaStartCalls(*function) == 0,
                "ordinary Win64 arg4 address inserted va_start") &&
         expect(hasLoadFromRegister(*function, rsp),
                "ordinary Win64 arg4 address test unexpectedly changed") &&
         verifyOk(module,
                  "module failed verifier after Win64 arg4 address test");
}

void attachAArch64TestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__aarch64_vararg_test";
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  for (llvm::StringRef name : {"q0", "q1", "q2", "q3",
                               "q4", "q5", "q6", "q7"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 16;
    input.MetaType = "float";
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }
  for (llvm::StringRef name : {"x0", "x1", "x2", "x3",
                               "x4", "x5", "x6", "x7"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "x0";
  abi.Outputs.push_back(output);
  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "x0";
  abi.Effects.push_back(killed);
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

struct AArch64TestRegisters {
  llvm::GlobalVariable *Sp = nullptr;
  std::vector<llvm::GlobalVariable *> X;
  std::vector<llvm::GlobalVariable *> Z;
};

AArch64TestRegisters createAArch64TestRegisters(llvm::Module &module) {
  AArch64TestRegisters regs;
  regs.Sp = createRegisterGlobal(module, "sp");
  auto *i256Type = llvm::IntegerType::get(module.getContext(), 256);
  for (unsigned index = 0; index < 8; ++index) {
    regs.X.push_back(createRegisterGlobal(
        module, "x" + std::to_string(index)));
    regs.Z.push_back(createRegisterGlobal(
        module, "z" + std::to_string(index), i256Type, 0, 32));
  }
  return regs;
}

void emitAArch64Saves(llvm::IRBuilder<> &builder, llvm::Module &module,
                      llvm::AllocaInst *frame,
                      const AArch64TestRegisters &regs, uint64_t fixedGp,
                      uint64_t fixedFp, uint64_t gpTop, uint64_t vrTop,
                      int skipGpIndex = -1) {
  llvm::LLVMContext &context = module.getContext();
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  for (uint64_t index = fixedGp; index < 8; ++index) {
    if (static_cast<int>(index) == skipGpIndex) {
      continue;
    }
    std::string name = "x" + std::to_string(index);
    llvm::Value *value =
        loadRegister(builder, regs.X[index], name, "saved." + name);
    builder.CreateStore(
        value, emitFramePointer(builder, frame,
                                gpTop - (8 - index) * 8));
  }
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i128Type, 256, 128);
  for (uint64_t index = fixedFp; index < 8; ++index) {
    std::string name = "q" + std::to_string(index);
    llvm::Value *value = builder.CreateCall(
        partialRead,
        {regs.Z[index], llvm::ConstantInt::get(i64Type, 0)}, name);
    builder.CreateStore(
        value, emitFramePointer(builder, frame,
                                vrTop - (8 - index) * 16));
  }
}

void emitAArch64ShrunkGpSaves(llvm::IRBuilder<> &builder,
                              llvm::AllocaInst *frame,
                              const AArch64TestRegisters &regs,
                              uint64_t fixedGp, uint64_t savedGpCount,
                              uint64_t gpTop) {
  uint64_t start = gpTop - savedGpCount * 8;
  for (uint64_t slot = 0; slot < savedGpCount; ++slot) {
    uint64_t index = fixedGp + slot;
    std::string name = "x" + std::to_string(index);
    llvm::Value *value =
        loadRegister(builder, regs.X[index], name, "saved." + name);
    builder.CreateStore(value,
                        emitFramePointer(builder, frame, start + slot * 8));
  }
}

bool framePointerOffsetForTest(llvm::Value *pointer, llvm::AllocaInst *frame,
                               uint64_t &offset) {
  pointer = pointer->stripPointerCasts();
  if (pointer == frame) {
    offset = 0;
    return true;
  }
  auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer);
  if (gep == nullptr || gep->getNumOperands() != 2 ||
      gep->getPointerOperand()->stripPointerCasts() != frame) {
    return false;
  }
  auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
  if (index == nullptr) {
    return false;
  }
  offset = index->getZExtValue();
  return true;
}

bool frameStoreInRange(llvm::Function &function, llvm::AllocaInst *frame,
                       uint64_t begin, uint64_t end) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    uint64_t offset = 0;
    if (framePointerOffsetForTest(store->getPointerOperand(), frame,
                                  offset) &&
        offset >= begin && offset < end) {
      return true;
    }
  }
  return false;
}

bool hasPartialReadFromRegister(llvm::Function &function,
                                llvm::GlobalVariable *global) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> partial =
        notdec::bin2llvm::parseNativeRegisterPartialRead(*call);
    if (partial && partial->Global == global) {
      return true;
    }
  }
  return false;
}

unsigned countLoadsFromRegister(llvm::Function &function,
                                const llvm::GlobalVariable *global) {
  unsigned count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load != nullptr &&
        load->getPointerOperand()->stripPointerCasts() == global) {
      ++count;
    }
  }
  return count;
}

llvm::CallInst *findAArch64VaStartCall(llvm::Function &function) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName().starts_with("llvm.va_start")) {
      return call;
    }
  }
  return nullptr;
}

unsigned countFrameLoadsInRange(llvm::Function &function,
                                llvm::AllocaInst *frame, uint64_t begin,
                                uint64_t end) {
  unsigned count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    uint64_t offset = 0;
    if (framePointerOffsetForTest(load->getPointerOperand(), frame, offset) &&
        offset >= begin && offset < end) {
      ++count;
    }
  }
  return count;
}

bool hasFrameAddressAt(llvm::Function &function, llvm::AllocaInst *frame,
                       uint64_t target) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    uint64_t offset = 0;
    if (framePointerOffsetForTest(&inst, frame, offset) && offset == target) {
      return true;
    }
  }
  return false;
}

struct AArch64FoldedVarArgFixture {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  llvm::LoadInst *FoldedLoad = nullptr;
  AArch64TestRegisters Regs;
};

enum class AArch64FoldedX2StoreMode {
  None,
  CoveredByPartialWrites,
  UncoveredReadAfter,
  OffsetGepAliasOverwrite,
};

// 构造 GCC -O1 open_safer / openat_safer 形态：入口只保存 x2 到 frame+72，
// 条件块初始化 frame+8 的 32 字节 va_list 且 __gr_offs=0/__vr_offs=0，
// 随后直接读取 frame+72（或经 load(__gr_top)-8 的未折叠地址链）取 i32。
AArch64FoldedVarArgFixture buildAArch64FoldedVarArgFixture(
    llvm::Module &module, llvm::StringRef functionName,
    bool unfoldedViaGrTop, bool emitFoldedLoad, bool emitExtraStateLoad,
    bool emitVaListEscapeCall,
    AArch64FoldedX2StoreMode x2StoreMode = AArch64FoldedX2StoreMode::None,
    bool grTopLoadBeforeFields1 = false) {
  llvm::LLVMContext &context = module.getContext();
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64FoldedVarArgFixture fixture;
  fixture.Regs = createAArch64TestRegisters(module);
  llvm::Function *sink = nullptr;
  if (emitVaListEscapeCall) {
    sink = llvm::Function::Create(
        llvm::FunctionType::get(voidType, {ptrType}, false),
        llvm::GlobalValue::ExternalLinkage, "observe_va_list", module);
  }
  fixture.Function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", fixture.Function);
  llvm::IRBuilder<> builder(entry);
  fixture.Frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 80), nullptr, "notdec_stack.native");
  fixture.Frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry =
      loadRegister(builder, fixture.Regs.Sp, "sp", "sp.entry");
  llvm::Value *savedX2 =
      loadRegister(builder, fixture.Regs.X[2], "x2", "saved.x2");
  builder.CreateStore(savedX2,
                      emitFramePointer(builder, fixture.Frame, 72));
  llvm::BasicBlock *initBlock =
      llvm::BasicBlock::Create(context, "va.init", fixture.Function);
  builder.CreateBr(initBlock);
  llvm::IRBuilder<> initBuilder(initBlock);
  initBuilder.CreateStore(spEntry,
                          emitFramePointer(initBuilder, fixture.Frame, 8));
  llvm::Value *earlyGrTop = nullptr;
  if (grTopLoadBeforeFields1 && unfoldedViaGrTop) {
    earlyGrTop = initBuilder.CreateLoad(
        i64Type, emitFramePointer(initBuilder, fixture.Frame, 16),
        "gr.top.early");
  }
  initBuilder.CreateStore(spEntry,
                          emitFramePointer(initBuilder, fixture.Frame, 16));
  llvm::Value *vrTopInt = initBuilder.CreatePtrToInt(
      emitFramePointer(initBuilder, fixture.Frame, 64), i64Type, "vr.top");
  initBuilder.CreateStore(vrTopInt,
                          emitFramePointer(initBuilder, fixture.Frame, 24));
  initBuilder.CreateStore(llvm::ConstantInt::get(i32Type, 0),
                          emitFramePointer(initBuilder, fixture.Frame, 32));
  initBuilder.CreateStore(llvm::ConstantInt::get(i32Type, 0),
                          emitFramePointer(initBuilder, fixture.Frame, 36));
  if (emitFoldedLoad) {
    if (unfoldedViaGrTop) {
      llvm::Value *grTop = earlyGrTop;
      if (grTop == nullptr) {
        grTop = initBuilder.CreateLoad(
            i64Type, emitFramePointer(initBuilder, fixture.Frame, 16),
            "gr.top.load");
      }
      llvm::Value *minusEight = initBuilder.CreateSub(
          grTop, llvm::ConstantInt::get(i64Type, 8), "gr.top.minus8");
      llvm::Value *x2Alias = nullptr;
      if (x2StoreMode == AArch64FoldedX2StoreMode::OffsetGepAliasOverwrite) {
        x2Alias = initBuilder.CreateGEP(
            llvm::Type::getInt8Ty(context), fixture.Regs.X[2],
            llvm::ConstantInt::get(i64Type, 8), "x2.alias");
      }
      if (x2StoreMode != AArch64FoldedX2StoreMode::None) {
        storeRegister(initBuilder, fixture.Regs.X[2], minusEight, "x2");
      }
      if (x2Alias != nullptr) {
        initBuilder.CreateStore(llvm::ConstantInt::get(i64Type, 0), x2Alias);
      }
      llvm::Value *foldedAddress = initBuilder.CreateIntToPtr(
          minusEight, ptrType, "gr.top.addr");
      fixture.FoldedLoad = initBuilder.CreateLoad(
          i32Type, foldedAddress, "folded.va.arg");
    } else {
      fixture.FoldedLoad = initBuilder.CreateLoad(
          i32Type, emitFramePointer(initBuilder, fixture.Frame, 72),
          "folded.va.arg");
    }
    if (x2StoreMode == AArch64FoldedX2StoreMode::CoveredByPartialWrites) {
      // open_safer 真实形态：store %sub, ptr @x2 之后紧跟两条
      // partial_write 覆盖满 x2 的 [0:32) 与 [32:64)。
      llvm::Function *write32 =
          notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
              module, ptrType, i32Type, 64, 32);
      initBuilder.CreateCall(
          write32, {fixture.Regs.X[2], fixture.FoldedLoad,
                    llvm::ConstantInt::get(i64Type, 0)});
      initBuilder.CreateCall(
          write32, {fixture.Regs.X[2],
                    llvm::ConstantInt::get(i32Type, 0),
                    llvm::ConstantInt::get(i64Type, 32)});
    } else if (x2StoreMode ==
               AArch64FoldedX2StoreMode::UncoveredReadAfter) {
      // 负例：写入 @x2 的折叠地址在未覆盖前被读回，必须保守跳过。
      llvm::Value *readX2 =
          initBuilder.CreateLoad(i64Type, fixture.Regs.X[2], "x2.read");
      initBuilder.CreateStore(
          readX2, emitFramePointer(initBuilder, fixture.Frame, 48));
    }
    initBuilder.CreateStore(
        fixture.FoldedLoad,
        emitFramePointer(initBuilder, fixture.Frame, 0));
  }
  if (emitExtraStateLoad) {
    llvm::LoadInst *extra = initBuilder.CreateLoad(
        i32Type, emitFramePointer(initBuilder, fixture.Frame, 32),
        "extra.gr.offs");
    initBuilder.CreateStore(
        extra, emitFramePointer(initBuilder, fixture.Frame, 44));
  }
  if (sink != nullptr) {
    initBuilder.CreateCall(
        sink, {emitFramePointer(initBuilder, fixture.Frame, 8)});
  }
  initBuilder.CreateRetVoid();
  return fixture;
}

bool checkAArch64FoldedSingleGpVaArgRewritten(
    bool unfoldedViaGrTop, const char *caseName,
    AArch64FoldedX2StoreMode x2StoreMode = AArch64FoldedX2StoreMode::None) {
  llvm::LLVMContext context;
  llvm::Module module(
      unfoldedViaGrTop ? "aarch64-vararg-folded-single-gp-unfolded"
                       : "aarch64-vararg-folded-single-gp",
      context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  AArch64FoldedVarArgFixture fixture = buildAArch64FoldedVarArgFixture(
      module, "aarch64_folded_single_gp_va_arg", unfoldedViaGrTop,
      /*emitFoldedLoad=*/true, /*emitExtraStateLoad=*/false,
      /*emitVaListEscapeCall=*/false, x2StoreMode);
  llvm::Function &function = *fixture.Function;
  llvm::AllocaInst *frame = fixture.Frame;
  AArch64TestRegisters &regs = fixture.Regs;

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  bool foldedAddressChainRemains = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (binary == nullptr || !binary->getType()->isIntegerTy(64)) {
      continue;
    }
    if (binary->getOpcode() == llvm::Instruction::Sub) {
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (constant != nullptr && constant->getSExtValue() == 8) {
        foldedAddressChainRemains = true;
      }
    } else if (binary->getOpcode() == llvm::Instruction::Add) {
      auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
      auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if ((rhs != nullptr && rhs->getSExtValue() == -8) ||
          (lhs != nullptr && lhs->getSExtValue() == -8)) {
        foldedAddressChainRemains = true;
      }
    }
  }
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(function);
  llvm::CallInst *vaStart = findAArch64VaStartCall(function);
  uint64_t vaStartOffset = 0;
  bool vaStartAtVaList =
      vaStart != nullptr && vaStart->arg_size() == 1 &&
      framePointerOffsetForTest(vaStart->getArgOperand(0), frame,
                                vaStartOffset) &&
      vaStartOffset == 8;
  llvm::VAArgInst *vaArg = nullptr;
  unsigned vaArgCount = 0;
  bool vaArgStoresFoldedResult = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *candidate = llvm::dyn_cast<llvm::VAArgInst>(&inst);
    if (candidate != nullptr) {
      vaArg = candidate;
      ++vaArgCount;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *storedVaArg =
        llvm::dyn_cast<llvm::VAArgInst>(store->getValueOperand());
    if (storedVaArg == nullptr) {
      continue;
    }
    uint64_t storeOffset = 0;
    if (framePointerOffsetForTest(store->getPointerOperand(), frame,
                                  storeOffset) &&
        storeOffset == 0 && storedVaArg->getType()->isIntegerTy(32)) {
      vaArgStoresFoldedResult = true;
    }
  }
  if (vaArg != nullptr) {
    // Keep the single-va_arg contract explicit for the rewrites below.
    vaArgStoresFoldedResult =
        vaArgStoresFoldedResult && vaArgCount == 1;
  }
  uint64_t vaArgOffset = 0;
  bool vaArgAtVaList =
      vaArg != nullptr && vaArgCount == 1 &&
      vaArg->getType()->isIntegerTy(32) &&
      framePointerOffsetForTest(vaArg->getPointerOperand(), frame,
                                vaArgOffset) &&
      vaArgOffset == 8;
  std::string messagePrefix = std::string(caseName) + ": ";
  auto check = [&](bool condition, const char *suffix) {
    std::string message = messagePrefix + suffix;
    return expect(condition, message.c_str());
  };
  return check(summary.FunctionsDetected == 1,
               "AArch64 folded single-GP va_arg were not detected") &&
         check(summary.FunctionsRewritten == 1,
               "AArch64 folded single-GP va_arg were not rewritten") &&
         check(summary.RegisterSavesRemoved == 1,
               "AArch64 folded single-GP save removal count wrong") &&
         check(summary.VaListFieldStoresRemoved == 5,
               "AArch64 folded single-GP field store removal count wrong") &&
         check(summary.VaStartCallsInserted == 1 &&
                   countVaStartCalls(function) == 1,
               "AArch64 folded single-GP va_start count wrong") &&
         check(info.has_value() && info->FixedGp == 2 &&
                   info->FixedFp == 8 && info->SaveAreaOffset == 72 &&
                   info->VaListOffset == 8,
               "AArch64 folded single-GP recovered wrong info") &&
         check(info.has_value() && info->SavedRegisters == "x2",
               "AArch64 folded single-GP recovered wrong saved registers") &&
         check(hasVarArgMetadataField(function,
                                      "source=aarch64_aapcs64_pattern") &&
                   hasVarArgMetadataField(function, "fixed_gp=2") &&
                   hasVarArgMetadataField(function, "fixed_fp=8") &&
                   hasVarArgMetadataField(function, "saved=x2"),
               "AArch64 folded single-GP vararg metadata missing") &&
         check(vaStartAtVaList && vaArgAtVaList && vaArgStoresFoldedResult,
               "AArch64 folded single-GP did not become va_start + va_arg") &&
         check(!hasLoadFromRegister(function, regs.X[2]) &&
                   !hasLoadFromRegister(function, regs.Sp),
               "AArch64 folded single-GP save register reads survived") &&
         check(!frameStoreInRange(function, frame, 8, 40) &&
                   !frameStoreInRange(function, frame, 72, 80),
               "AArch64 folded single-GP stores survived") &&
         check(countFrameLoadsInRange(function, frame, 72, 73) == 0 &&
                   !hasFrameAddressAt(function, frame, 72),
               "AArch64 folded single-GP save-area address chain survived") &&
         check(!unfoldedViaGrTop ||
                   (countFrameLoadsInRange(function, frame, 16, 17) == 0 &&
                    !foldedAddressChainRemains),
               "AArch64 folded single-GP __gr_top load survived") &&
         check(x2StoreMode !=
                       AArch64FoldedX2StoreMode::CoveredByPartialWrites ||
                   !hasStoreToRegister(function, regs.X[2]),
               "AArch64 folded single-GP dead folded-address store survived") &&
         verifyOk(module,
                  "module failed verifier after folded single-GP rewrite");
}

bool testAArch64FoldedSingleGpVaArgIsRewritten() {
  return checkAArch64FoldedSingleGpVaArgRewritten(/*unfoldedViaGrTop=*/false,
                                                  "direct-folded");
}

bool testAArch64FoldedSingleGpVaArgViaGrTopLoadIsRewritten() {
  return checkAArch64FoldedSingleGpVaArgRewritten(/*unfoldedViaGrTop=*/true,
                                                  "gr-top-minus8-folded");
}

bool testAArch64FoldedSingleGpViaGrTopWithDeadX2StoreIsRewritten() {
  return checkAArch64FoldedSingleGpVaArgRewritten(
      /*unfoldedViaGrTop=*/true, "gr-top-minus8-dead-x2-store",
      AArch64FoldedX2StoreMode::CoveredByPartialWrites);
}

bool checkAArch64FoldedSingleGpVaArgRejected(bool emitFoldedLoad,
                                             bool emitExtraStateLoad,
                                             bool emitVaListEscapeCall,
                                             const char *caseName,
                                             bool unfoldedViaGrTop = false,
                                             AArch64FoldedX2StoreMode
                                                 x2StoreMode =
                                                     AArch64FoldedX2StoreMode::
                                                          None,
                                             bool grTopLoadBeforeFields1 =
                                                 false) {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-folded-negative", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  AArch64FoldedVarArgFixture fixture = buildAArch64FoldedVarArgFixture(
      module, "aarch64_folded_single_gp_negative", unfoldedViaGrTop,
      emitFoldedLoad, emitExtraStateLoad, emitVaListEscapeCall, x2StoreMode,
      grTopLoadBeforeFields1);
  llvm::Function &function = *fixture.Function;
  llvm::AllocaInst *frame = fixture.Frame;
  AArch64TestRegisters &regs = fixture.Regs;

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  bool hasVaArg = false;
  bool hasX2ReadAfterStore = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    hasVaArg |= llvm::isa<llvm::VAArgInst>(&inst);
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load != nullptr && load->getName() == "x2.read") {
      hasX2ReadAfterStore = true;
    }
  }
  std::string messagePrefix = std::string(caseName) + ": ";
  auto check = [&](bool condition, const char *suffix) {
    std::string message = messagePrefix + suffix;
    return expect(condition, message.c_str());
  };
  return check(summary.FunctionsDetected == 0,
               "folded single-GP negative was detected as vararg") &&
         check(summary.FunctionsRewritten == 0,
               "folded single-GP negative was rewritten") &&
         check(!notdec::bin2llvm::isNativeVarArgFunction(function),
               "folded single-GP negative got vararg metadata") &&
         check(countVaStartCalls(function) == 0 && !hasVaArg,
               "folded single-GP negative inserted vararg instructions") &&
         check(hasLoadFromRegister(function, regs.Sp) &&
                   hasLoadFromRegister(function, regs.X[2]),
               "folded single-GP negative unexpectedly changed reads") &&
         check(frameStoreInRange(function, frame, 8, 40) &&
                   frameStoreInRange(function, frame, 72, 80),
               "folded single-GP negative removed stores") &&
         check(x2StoreMode !=
                       AArch64FoldedX2StoreMode::UncoveredReadAfter ||
                   (hasStoreToRegister(function, regs.X[2]) &&
                    hasX2ReadAfterStore),
               "folded single-GP negative lost uncovered x2 store/read") &&
         check(x2StoreMode !=
                       AArch64FoldedX2StoreMode::OffsetGepAliasOverwrite ||
                   hasStoreToRegister(function, regs.X[2]),
               "folded single-GP negative lost offset-GEP alias store") &&
         verifyOk(module,
                  "module failed verifier after folded single-GP negative");
}

bool testAArch64FoldedSingleGpViaGrTopWithUncoveredX2StoreIsSkipped() {
  return checkAArch64FoldedSingleGpVaArgRejected(
      /*emitFoldedLoad=*/true, /*emitExtraStateLoad=*/false,
      /*emitVaListEscapeCall=*/false, "gr-top-minus8-uncovered-x2-store",
      /*unfoldedViaGrTop=*/true,
      AArch64FoldedX2StoreMode::UncoveredReadAfter);
}

bool testAArch64FoldedZeroOffsWithoutMatchingLoadIsSkipped() {
  return checkAArch64FoldedSingleGpVaArgRejected(
             /*emitFoldedLoad=*/false, /*emitExtraStateLoad=*/false,
             /*emitVaListEscapeCall=*/false, "missing-load") &&
         checkAArch64FoldedSingleGpVaArgRejected(
             /*emitFoldedLoad=*/true, /*emitExtraStateLoad=*/true,
             /*emitVaListEscapeCall=*/false, "extra-va-list-read") &&
         checkAArch64FoldedSingleGpVaArgRejected(
             /*emitFoldedLoad=*/true, /*emitExtraStateLoad=*/false,
             /*emitVaListEscapeCall=*/true, "va-list-escape");
}

// AArch64 echo FUN_5558（version_etc）形态：fixed_gp=4, fixed_fp=0，
// GP 保存 x4..x7 在 frame+224..255，VR 保存 q0..q7 在 frame+96..223，
// va_list 在 frame+40，__stack/__gr_top 为入口 %sp（EntryStackPointer+0），
// __vr_top 为 ptrtoint(frame+224)，随后按值拷贝 va_list。
bool testAArch64VersionEtcVarArgPrologueIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-version-etc", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  // x0..x7（及 x8）在返回/普通调用前必须保守保留；用 x9 作为纯死中转
  // 临时寄存器，继续验证死 scratch store 清理。
  llvm::GlobalVariable *scratchX9 = createRegisterGlobal(module, "x9");
  auto *stackGuard = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "__stack_chk_guard");
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_version_etc", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 256), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64Saves(builder, module, frame, regs, 4, 0, 256, 224);
  llvm::Value *guard = builder.CreateLoad(i64Type, stackGuard, "guard");
  builder.CreateStore(guard, emitFramePointer(builder, frame, 72));
  builder.CreateStore(spEntry, scratchX9);
  llvm::Value *va0 = emitFramePointer(builder, frame, 40);
  llvm::Value *va8 = emitFramePointer(builder, frame, 48);
  llvm::Value *va16 = emitFramePointer(builder, frame, 56);
  builder.CreateStore(spEntry, va0);
  builder.CreateStore(spEntry, va8);
  llvm::Value *vrTopInt = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 224), i64Type, "vr.top");
  builder.CreateStore(vrTopInt, scratchX9);
  builder.CreateStore(vrTopInt, va16);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -32),
                      emitFramePointer(builder, frame, 64));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -128),
                      emitFramePointer(builder, frame, 68));
  llvm::Value *copy0 = builder.CreateLoad(i128Type, va0, "copy0");
  llvm::Value *copy1 = builder.CreateLoad(i128Type, va16, "copy1");
  builder.CreateStore(copy0, emitFramePointer(builder, frame, 0));
  builder.CreateStore(copy1, emitFramePointer(builder, frame, 16));
  builder.CreateRetVoid();

  std::optional<notdec::bin2llvm::NativeAbiSpec> abi =
      notdec::bin2llvm::readNativeAbiMetadata(module);
  if (!expect(abi.has_value() &&
                  notdec::bin2llvm::isAArch64Abi(*abi),
              "AArch64 ABI metadata was not recognized")) {
    return false;
  }
  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  llvm::CallInst *vaStart = findAArch64VaStartCall(*function);
  uint64_t vaStartOffset = 0;
  bool vaStartAtVaList =
      vaStart != nullptr && vaStart->arg_size() == 1 &&
      framePointerOffsetForTest(vaStart->getArgOperand(0), frame,
                                vaStartOffset) &&
      vaStartOffset == 40;
  bool suffixRegsRemoved = true;
  for (unsigned index = 4; index < 8; ++index) {
    suffixRegsRemoved &=
        !hasLoadFromRegister(*function, regs.X[index]);
  }
  bool floatRegsRemoved = true;
  for (unsigned index = 0; index < 8; ++index) {
    floatRegsRemoved &=
        !hasPartialReadFromRegister(*function, regs.Z[index]);
  }
  return expect(summary.FunctionsDetected == 1,
                "AArch64 version_etc prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "AArch64 version_etc prologue was not rewritten") &&
         expect(summary.RegisterSavesRemoved == 12,
                "AArch64 version_etc save removal count wrong") &&
         expect(summary.VaListFieldStoresRemoved == 5,
                "AArch64 version_etc field store removal count wrong") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*function) == 1,
                "AArch64 version_etc va_start count wrong") &&
         expect(info.has_value() && info->FixedGp == 4 &&
                    info->FixedFp == 0 && info->SaveAreaOffset == 224 &&
                    info->VaListOffset == 40,
                "AArch64 version_etc recovered wrong info") &&
         expect(info.has_value() &&
                    info->SavedRegisters ==
                        "x4,x5,x6,x7,z0,z1,z2,z3,z4,z5,z6,z7",
                "AArch64 version_etc recovered wrong saved registers") &&
         expect(hasVarArgMetadataField(*function,
                                       "source=aarch64_aapcs64_pattern") &&
                    hasVarArgMetadataField(*function, "fixed_gp=4") &&
                    hasVarArgMetadataField(*function, "fixed_fp=0"),
                "AArch64 version_etc vararg metadata missing") &&
         expect(vaStartAtVaList,
                "AArch64 version_etc va_start did not target va_list") &&
         expect(suffixRegsRemoved && floatRegsRemoved,
                "AArch64 version_etc save register reads survived") &&
         expect(!hasLoadFromRegister(*function, regs.Sp),
                "AArch64 version_etc left an sp register read") &&
         expect(!hasStoreToRegister(*function, scratchX9),
                "AArch64 version_etc left dead scratch register store") &&
         expect(!frameStoreInRange(*function, frame, 40, 72),
                "AArch64 version_etc va_list field stores survived") &&
         expect(!frameStoreInRange(*function, frame, 96, 256),
                "AArch64 version_etc save stores survived") &&
         verifyOk(module,
                  "module failed verifier after AArch64 version_etc rewrite");
}

bool checkAArch64DbgPrintfVariant(bool grTopViaPtrToInt) {
  llvm::LLVMContext context;
  llvm::Module module(
      grTopViaPtrToInt ? "aarch64-vararg-dbg-printf-ptroint"
                       : "aarch64-vararg-dbg-printf-add",
      context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  auto *stackGuard = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "__stack_chk_guard");
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type, i64Type, i64Type, i64Type},
                              false),
      llvm::GlobalValue::ExternalLinkage, "fwrite", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_dbg_printf", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 304), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  llvm::Value *frameSp = builder.CreateSub(
      spEntry, llvm::ConstantInt::get(i64Type, 304), "sp.frame");
  builder.CreateStore(frameSp, regs.Sp);
  emitAArch64Saves(builder, module, frame, regs, 1, 0, 304, 240);
  llvm::Value *guard = builder.CreateLoad(i64Type, stackGuard, "guard");
  builder.CreateStore(guard, emitFramePointer(builder, frame, 72));
  builder.CreateCall(sink, {llvm::ConstantInt::get(i64Type, 1),
                            llvm::ConstantInt::get(i64Type, 2),
                            llvm::ConstantInt::get(i64Type, 3),
                            llvm::ConstantInt::get(i64Type, 4)});
  llvm::Value *spCurr =
      loadRegister(builder, regs.Sp, "sp", "sp.curr");
  llvm::Value *stackAddr = builder.CreateAdd(
      spCurr, llvm::ConstantInt::get(i64Type, 304), "stack.addr");
  builder.CreateStore(stackAddr, regs.X[0]);
  builder.CreateStore(stackAddr, emitFramePointer(builder, frame, 40));
  llvm::Value *grTopValue = stackAddr;
  if (grTopViaPtrToInt) {
    grTopValue = builder.CreatePtrToInt(
        emitFramePointer(builder, frame, 304), i64Type, "gr.top");
  }
  builder.CreateStore(grTopValue, emitFramePointer(builder, frame, 48));
  llvm::Value *vrTopInt = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 240), i64Type, "vr.top");
  builder.CreateStore(vrTopInt, regs.X[0]);
  builder.CreateStore(vrTopInt, emitFramePointer(builder, frame, 56));
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 4294967240ULL), regs.X[0]);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -56),
                      emitFramePointer(builder, frame, 64));
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 4294967168ULL), regs.X[0]);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -128),
                      emitFramePointer(builder, frame, 68));
  llvm::Value *copy0 =
      builder.CreateLoad(i128Type, emitFramePointer(builder, frame, 40),
                         "copy0");
  llvm::Value *copy1 =
      builder.CreateLoad(i128Type, emitFramePointer(builder, frame, 56),
                         "copy1");
  builder.CreateStore(copy0, emitFramePointer(builder, frame, 0));
  builder.CreateStore(copy1, emitFramePointer(builder, frame, 16));
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  bool suffixRegsRemoved = true;
  for (unsigned index = 1; index < 8; ++index) {
    suffixRegsRemoved &=
        !hasLoadFromRegister(*function, regs.X[index]);
  }
  bool floatRegsRemoved = true;
  for (unsigned index = 0; index < 8; ++index) {
    floatRegsRemoved &=
        !hasPartialReadFromRegister(*function, regs.Z[index]);
  }
  llvm::CallInst *vaStart = findAArch64VaStartCall(*function);
  uint64_t vaStartOffset = 0;
  bool vaStartAtVaList =
      vaStart != nullptr && vaStart->arg_size() == 1 &&
      framePointerOffsetForTest(vaStart->getArgOperand(0), frame,
                                vaStartOffset) &&
      vaStartOffset == 40;
  return expect(summary.FunctionsDetected == 1,
                "AArch64 dbg_printf prologue was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "AArch64 dbg_printf prologue was not rewritten") &&
         expect(summary.RegisterSavesRemoved == 15,
                "AArch64 dbg_printf save removal count wrong") &&
         expect(summary.VaListFieldStoresRemoved == 5,
                "AArch64 dbg_printf field store removal count wrong") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*function) == 1,
                "AArch64 dbg_printf va_start count wrong") &&
         expect(info.has_value() && info->FixedGp == 1 &&
                    info->FixedFp == 0 && info->SaveAreaOffset == 248 &&
                    info->VaListOffset == 40,
                "AArch64 dbg_printf recovered wrong info") &&
         expect(info.has_value() &&
                    info->SavedRegisters ==
                        "x1,x2,x3,x4,x5,x6,x7,z0,z1,z2,z3,z4,z5,z6,z7",
                "AArch64 dbg_printf recovered wrong saved registers") &&
         expect(hasVarArgMetadataField(*function,
                                       "source=aarch64_aapcs64_pattern") &&
                    hasVarArgMetadataField(*function, "fixed_gp=1") &&
                    hasVarArgMetadataField(*function, "fixed_fp=0"),
                "AArch64 dbg_printf vararg metadata missing") &&
         expect(vaStartAtVaList,
                "AArch64 dbg_printf va_start did not target va_list") &&
         expect(suffixRegsRemoved && floatRegsRemoved,
                "AArch64 dbg_printf save register reads survived") &&
         expect(countLoadsFromRegister(*function, regs.Sp) == 1,
                "AArch64 dbg_printf va_list sp read was not cleaned") &&
         expect(!frameStoreInRange(*function, frame, 40, 72),
                "AArch64 dbg_printf va_list field stores survived") &&
         expect(!frameStoreInRange(*function, frame, 112, 240) &&
                    !frameStoreInRange(*function, frame, 248, 304),
                "AArch64 dbg_printf save stores survived") &&
         verifyOk(module,
                  "module failed verifier after AArch64 dbg_printf rewrite");
}

bool testAArch64DbgPrintfVarArgPrologueIsRewritten() {
  return checkAArch64DbgPrintfVariant(false) &&
         checkAArch64DbgPrintfVariant(true);
}

bool testAArch64VarArgRejectsIncompleteSaveArea() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-negative-missing-x7", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_vararg_missing_x7",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 256), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64Saves(builder, module, frame, regs, 4, 0, 256, 224,
                   /*skipGpIndex=*/7);
  builder.CreateStore(spEntry, emitFramePointer(builder, frame, 40));
  builder.CreateStore(spEntry, emitFramePointer(builder, frame, 48));
  llvm::Value *vrTopInt = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 224), i64Type, "vr.top");
  builder.CreateStore(vrTopInt, emitFramePointer(builder, frame, 56));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -32),
                      emitFramePointer(builder, frame, 64));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -128),
                      emitFramePointer(builder, frame, 68));
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "incomplete AArch64 save area was detected as vararg") &&
         expect(summary.FunctionsRewritten == 0,
                "incomplete AArch64 save area was rewritten") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*function),
                "incomplete AArch64 save area got vararg metadata") &&
         expect(countVaStartCalls(*function) == 0,
                "incomplete AArch64 save area inserted va_start") &&
         expect(hasLoadFromRegister(*function, regs.Sp) &&
                    hasLoadFromRegister(*function, regs.X[4]),
                "incomplete AArch64 save area unexpectedly changed") &&
         expect(frameStoreInRange(*function, frame, 40, 72),
                "incomplete AArch64 save area removed field stores") &&
         verifyOk(module,
                  "module failed verifier after incomplete save area test");
}

bool testAArch64VarArgRejectsGrOffsMismatch() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-negative-gr-offs-mismatch", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_vararg_gr_offs_mismatch",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 256), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64Saves(builder, module, frame, regs, 4, 0, 256, 224);
  builder.CreateStore(spEntry, emitFramePointer(builder, frame, 40));
  builder.CreateStore(spEntry, emitFramePointer(builder, frame, 48));
  llvm::Value *vrTopInt = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 224), i64Type, "vr.top");
  builder.CreateStore(vrTopInt, emitFramePointer(builder, frame, 56));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -40),
                      emitFramePointer(builder, frame, 64));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -128),
                      emitFramePointer(builder, frame, 68));
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "AArch64 gr_offs mismatch was detected as vararg") &&
         expect(summary.FunctionsRewritten == 0,
                "AArch64 gr_offs mismatch was rewritten") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*function),
                "AArch64 gr_offs mismatch got vararg metadata") &&
         expect(countVaStartCalls(*function) == 0,
                "AArch64 gr_offs mismatch inserted va_start") &&
         expect(hasLoadFromRegister(*function, regs.Sp) &&
                    hasLoadFromRegister(*function, regs.X[7]),
                "AArch64 gr_offs mismatch unexpectedly changed") &&
         expect(frameStoreInRange(*function, frame, 40, 72),
                "AArch64 gr_offs mismatch removed field stores") &&
         verifyOk(module,
                  "module failed verifier after gr_offs mismatch test");
}

// AArch64 GCC tree-stdarg 收缩保存区（FUN_b050 rpl_fcntl 形态）：
// __gr_offs=-32 只保存 x2..x5 至 frame+96..127（gpTop=frameSize=128），
// 不保存任何 VR，__vr_offs=0，__gr_top/__stack 为入口 %sp，
// __vr_top 为保存区底端 frame+96。重写后 fixed_gp=2、saved=x2..x5。
bool testAArch64ShrunkStdargSaveAreaIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-shrunk-save-area", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_shrunk_stdarg_save_area",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64ShrunkGpSaves(builder, frame, regs, /*fixedGp=*/2,
                           /*savedGpCount=*/4, /*gpTop=*/128);
  llvm::Value *va0 = emitFramePointer(builder, frame, 8);
  llvm::Value *va8 = emitFramePointer(builder, frame, 16);
  llvm::Value *va16 = emitFramePointer(builder, frame, 24);
  llvm::Value *va24 = emitFramePointer(builder, frame, 32);
  llvm::Value *va28 = emitFramePointer(builder, frame, 36);
  builder.CreateStore(spEntry, va0);
  builder.CreateStore(spEntry, va8);
  llvm::Value *vrTopInt = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 96), i64Type, "vr.top");
  builder.CreateStore(vrTopInt, va16);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -32), va24);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 0), va28);
  // 重写后函数体后续读取 va_list 字段仍是合法 IR。
  builder.CreateLoad(i64Type, va0, "later.stack");
  builder.CreateLoad(i64Type, va8, "later.gr_top");
  builder.CreateLoad(i32Type, va24, "later.gr_offs");
  builder.CreateLoad(i32Type, va28, "later.vr_offs");
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  llvm::CallInst *vaStart = findAArch64VaStartCall(*function);
  uint64_t vaStartOffset = 0;
  bool vaStartAtVaList =
      vaStart != nullptr && vaStart->arg_size() == 1 &&
      framePointerOffsetForTest(vaStart->getArgOperand(0), frame,
                                vaStartOffset) &&
      vaStartOffset == 8;
  bool suffixRegsRemoved = true;
  for (unsigned index = 2; index <= 5; ++index) {
    suffixRegsRemoved &= !hasLoadFromRegister(*function, regs.X[index]);
  }
  return expect(summary.FunctionsDetected == 1,
                "AArch64 shrunk save area was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "AArch64 shrunk save area was not rewritten") &&
         expect(summary.RegisterSavesRemoved == 4,
                "AArch64 shrunk save area removal count wrong") &&
         expect(summary.VaListFieldStoresRemoved == 5,
                "AArch64 shrunk save area field store removal count wrong") &&
         expect(summary.VaStartCallsInserted == 1 &&
                    countVaStartCalls(*function) == 1,
                "AArch64 shrunk save area va_start count wrong") &&
         expect(info.has_value() && info->FixedGp == 2 &&
                    info->FixedFp == 8 && info->SaveAreaOffset == 96 &&
                    info->VaListOffset == 8,
                "AArch64 shrunk save area recovered wrong info") &&
         expect(info.has_value() && info->SavedRegisters == "x2,x3,x4,x5",
                "AArch64 shrunk save area recovered wrong saved registers") &&
         expect(hasVarArgMetadataField(*function,
                                       "source=aarch64_aapcs64_pattern") &&
                    hasVarArgMetadataField(*function, "fixed_gp=2") &&
                    hasVarArgMetadataField(*function, "saved=x2,x3,x4,x5"),
                "AArch64 shrunk save area vararg metadata missing") &&
         expect(vaStartAtVaList,
                "AArch64 shrunk save area va_start did not target va_list") &&
         expect(suffixRegsRemoved,
                "AArch64 shrunk save area save register reads survived") &&
         expect(!hasLoadFromRegister(*function, regs.Sp),
                "AArch64 shrunk save area left an sp register read") &&
         expect(!frameStoreInRange(*function, frame, 8, 40),
                "AArch64 shrunk save area va_list field stores survived") &&
         expect(!frameStoreInRange(*function, frame, 96, 128),
                "AArch64 shrunk save area save stores survived") &&
         verifyOk(module,
                  "module failed verifier after AArch64 shrunk save area rewrite");
}

// tree-stdarg 收缩保存区必须按寄存器严格连续：保存 x2,x3,x5,x6 缺 x4，
// 即使偏移与 __gr_top 匹配也必须保守跳过。
bool testAArch64ShrunkSaveAreaRejectsNonContiguousRegs() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-shrunk-noncontiguous", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_shrunk_noncontiguous",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  const unsigned savedIndices[4] = {2, 3, 5, 6};
  for (unsigned slot = 0; slot < 4; ++slot) {
    unsigned index = savedIndices[slot];
    std::string name = "x" + std::to_string(index);
    llvm::Value *value =
        loadRegister(builder, regs.X[index], name, "saved." + name);
    builder.CreateStore(value,
                        emitFramePointer(builder, frame, 96 + slot * 8));
  }
  llvm::Value *va0 = emitFramePointer(builder, frame, 8);
  llvm::Value *va8 = emitFramePointer(builder, frame, 16);
  llvm::Value *va16 = emitFramePointer(builder, frame, 24);
  llvm::Value *va24 = emitFramePointer(builder, frame, 32);
  llvm::Value *va28 = emitFramePointer(builder, frame, 36);
  builder.CreateStore(spEntry, va0);
  builder.CreateStore(spEntry, va8);
  llvm::Value *vrTopInt = builder.CreatePtrToInt(
      emitFramePointer(builder, frame, 96), i64Type, "vr.top");
  builder.CreateStore(vrTopInt, va16);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -32), va24);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 0), va28);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "non-contiguous AArch64 save area was detected as vararg") &&
         expect(summary.FunctionsRewritten == 0,
                "non-contiguous AArch64 save area was rewritten") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*function),
                "non-contiguous AArch64 save area got vararg metadata") &&
         expect(countVaStartCalls(*function) == 0,
                "non-contiguous AArch64 save area inserted va_start") &&
         expect(hasLoadFromRegister(*function, regs.Sp) &&
                    hasLoadFromRegister(*function, regs.X[2]) &&
                    hasLoadFromRegister(*function, regs.X[3]) &&
                    hasLoadFromRegister(*function, regs.X[5]) &&
                    hasLoadFromRegister(*function, regs.X[6]),
                "non-contiguous AArch64 save area unexpectedly changed") &&
         expect(frameStoreInRange(*function, frame, 8, 40) &&
                    frameStoreInRange(*function, frame, 96, 128),
                "non-contiguous AArch64 save area removed stores") &&
         verifyOk(module,
                  "module failed verifier after non-contiguous save area test");
}

void emitAArch64VaListFields(llvm::IRBuilder<> &builder,
                             llvm::Module &module, llvm::AllocaInst *frame,
                             uint64_t vaListOffset, llvm::Value *spEntry,
                             llvm::Value *grTop, llvm::Value *vrTop,
                             int64_t grOffs, int64_t vrOffs) {
  llvm::LLVMContext &context = module.getContext();
  auto *i32Type = llvm::Type::getInt32Ty(context);
  builder.CreateStore(spEntry,
                      emitFramePointer(builder, frame, vaListOffset));
  builder.CreateStore(grTop,
                      emitFramePointer(builder, frame, vaListOffset + 8));
  builder.CreateStore(vrTop,
                      emitFramePointer(builder, frame, vaListOffset + 16));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, grOffs),
                      emitFramePointer(builder, frame, vaListOffset + 24));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, vrOffs),
                      emitFramePointer(builder, frame, vaListOffset + 28));
}

// 正例：5 个 va_list 字段 store 乱序，先写 +24/+28，再定义 Fields[0] 的
// GEP 并写 +0；llvm.va_start 仍须支配后续使用并通过 verifier。
bool testAArch64VaListFieldsOutOfOrderIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-fields-out-of-order", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_fields_out_of_order",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64Saves(builder, module, frame, regs, /*fixedGp=*/4,
                   /*fixedFp=*/8, /*gpTop=*/128, /*vrTop=*/128);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, -32),
                      emitFramePointer(builder, frame, 32));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 0),
                      emitFramePointer(builder, frame, 36));
  llvm::Value *va0 = emitFramePointer(builder, frame, 8);
  llvm::Value *va8 = emitFramePointer(builder, frame, 16);
  llvm::Value *va16 = emitFramePointer(builder, frame, 24);
  builder.CreateStore(spEntry, va0);
  builder.CreateStore(spEntry, va8);
  builder.CreateStore(spEntry, va16);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  llvm::CallInst *vaStart = findAArch64VaStartCall(*function);
  uint64_t vaStartOffset = 0;
  return expect(summary.FunctionsDetected == 1,
                "out-of-order va_list fields were not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "out-of-order va_list fields were not rewritten") &&
         expect(summary.VaListFieldStoresRemoved == 5 &&
                    summary.VaStartCallsInserted == 1,
                "out-of-order va_list rewrite counts wrong") &&
         expect(info.has_value() && info->FixedGp == 4 &&
                    info->FixedFp == 8 && info->VaListOffset == 8,
                "out-of-order va_list recovered wrong info") &&
         expect(vaStart != nullptr && vaStart->arg_size() == 1 &&
                    framePointerOffsetForTest(
                        vaStart->getArgOperand(0), frame, vaStartOffset) &&
                    vaStartOffset == 8,
                "out-of-order va_list va_start did not target va_list") &&
         expect(!frameStoreInRange(*function, frame, 8, 40),
                "out-of-order va_list field stores survived") &&
         verifyOk(module,
                  "module failed verifier after out-of-order va_list rewrite");
}

// 正例：合法 va_list 之外另有相邻两个 store i32 0 局部清零；候选误解析
// 失败必须跳过该候选而不是拒绝整个函数。
bool testAArch64UnrelatedAdjacentI32ZeroStoresAreIgnored() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-unrelated-i32-zero", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_unrelated_i32_zero",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64Saves(builder, module, frame, regs, /*fixedGp=*/4,
                   /*fixedFp=*/8, /*gpTop=*/128, /*vrTop=*/128);
  emitAArch64VaListFields(builder, module, frame, /*vaListOffset=*/8, spEntry,
                          spEntry, spEntry, /*grOffs=*/-32, /*vrOffs=*/0);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 0),
                      emitFramePointer(builder, frame, 72));
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 0),
                      emitFramePointer(builder, frame, 76));
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  llvm::CallInst *vaStart = findAArch64VaStartCall(*function);
  uint64_t vaStartOffset = 0;
  return expect(summary.FunctionsDetected == 1,
                "unrelated i32 zero stores rejected valid va_list") &&
         expect(summary.FunctionsRewritten == 1,
                "unrelated i32 zero stores prevented rewrite") &&
         expect(summary.VaListFieldStoresRemoved == 5 &&
                    summary.VaStartCallsInserted == 1,
                "unrelated i32 zero stores rewrite counts wrong") &&
         expect(vaStart != nullptr &&
                    framePointerOffsetForTest(
                        vaStart->getArgOperand(0), frame, vaStartOffset) &&
                    vaStartOffset == 8,
                "unrelated i32 zero stores va_start target wrong") &&
         expect(frameStoreInRange(*function, frame, 72, 80),
                "unrelated i32 zero stores were unexpectedly removed") &&
         expect(!frameStoreInRange(*function, frame, 8, 40),
                "valid va_list field stores survived") &&
         verifyOk(module,
                  "module failed verifier after unrelated zero store test");
}

// 正例：8 个固定 GP 参 + 0 浮点变参的纯栈变参函数没有 x7 GP 入口保存，
// __gr_offs == 0 && __vr_offs == 0 必须走普通纯栈路径而非 folded 模式。
bool testAArch64FixedGpPureStackVarArgIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-fixed-gp-pure-stack", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_fixed_gp_pure_stack",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64VaListFields(builder, module, frame, /*vaListOffset=*/8, spEntry,
                          spEntry, spEntry, /*grOffs=*/0, /*vrOffs=*/0);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::optional<notdec::bin2llvm::NativeVarArgInfo> info =
      notdec::bin2llvm::nativeVarArgInfo(*function);
  llvm::CallInst *vaStart = findAArch64VaStartCall(*function);
  uint64_t vaStartOffset = 0;
  return expect(summary.FunctionsDetected == 1,
                "fixed-GP pure-stack vararg was not detected") &&
         expect(summary.FunctionsRewritten == 1,
                "fixed-GP pure-stack vararg was not rewritten") &&
         expect(info.has_value() && info->FixedGp == 8 &&
                    info->FixedFp == 8 && info->VaListOffset == 8 &&
                    info->SavedRegisters.empty(),
                "fixed-GP pure-stack vararg recovered wrong info") &&
         expect(vaStart != nullptr &&
                    framePointerOffsetForTest(
                        vaStart->getArgOperand(0), frame, vaStartOffset) &&
                    vaStartOffset == 8,
                "fixed-GP pure-stack va_start target wrong") &&
         expect(!frameStoreInRange(*function, frame, 8, 40),
                "fixed-GP pure-stack va_list field stores survived") &&
         verifyOk(module,
                  "module failed verifier after pure-stack vararg rewrite");
}

bool checkAArch64ScratchX0StoreKept(bool callAfterStore,
                                    const char *caseName) {
  llvm::LLVMContext context;
  llvm::Module module(
      callAfterStore ? "aarch64-vararg-scratch-x0-call"
                     : "aarch64-vararg-scratch-x0-ret",
      context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *callee = nullptr;
  if (callAfterStore) {
    callee = llvm::Function::Create(
        llvm::FunctionType::get(voidType, {}, false),
        llvm::GlobalValue::ExternalLinkage, "scratch_sink", module);
  }
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage,
      callAfterStore ? "aarch64_scratch_x0_call"
                     : "aarch64_scratch_x0_ret",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64Saves(builder, module, frame, regs, /*fixedGp=*/4,
                   /*fixedFp=*/8, /*gpTop=*/128, /*vrTop=*/128);
  emitAArch64VaListFields(builder, module, frame, /*vaListOffset=*/8, spEntry,
                          spEntry, spEntry, /*grOffs=*/-32, /*vrOffs=*/0);
  storeRegister(builder, regs.X[0], spEntry, "x0");
  if (callAfterStore) {
    builder.CreateCall(callee, {});
  }
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  std::string messagePrefix = std::string(caseName) + ": ";
  auto check = [&](bool condition, const char *suffix) {
    std::string message = messagePrefix + suffix;
    return expect(condition, message.c_str());
  };
  return check(summary.FunctionsDetected == 1,
               "scratch x0 vararg was not detected") &&
         check(summary.FunctionsRewritten == 1,
               "scratch x0 vararg was not rewritten") &&
         check(summary.RegisterSavesRemoved == 4 &&
                   summary.VaListFieldStoresRemoved == 5,
               "scratch x0 rewrite counts wrong") &&
         check(hasStoreToRegister(*function, regs.X[0]),
               "live scratch x0 store was incorrectly removed") &&
         check(verifyOk(module,
                        "module failed verifier after scratch x0 test"),
               "module verification failed");
}

bool testAArch64ScratchX0StoreBeforeReturnIsKept() {
  return checkAArch64ScratchX0StoreKept(/*callAfterStore=*/false,
                                        "x0-store-before-ret");
}

bool testAArch64ScratchX0StoreBeforeCallIsKept() {
  return checkAArch64ScratchX0StoreKept(/*callAfterStore=*/true,
                                        "x0-store-before-call");
}

// 负例：入口块先改写 @x7 再存栈，该 store 不是入口参数保存，必须保守拒绝。
bool testAArch64OverwrittenX7EntrySaveIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-overwritten-x7", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_overwritten_x7",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  storeRegister(builder, regs.X[7], llvm::ConstantInt::get(i64Type, 1), "x7");
  llvm::Value *overwrittenX7 =
      loadRegister(builder, regs.X[7], "x7", "saved.x7");
  builder.CreateStore(overwrittenX7,
                      emitFramePointer(builder, frame, 120));
  emitAArch64VaListFields(builder, module, frame, /*vaListOffset=*/8, spEntry,
                          spEntry, spEntry, /*grOffs=*/-8, /*vrOffs=*/0);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "overwritten x7 entry save was detected as vararg") &&
         expect(summary.FunctionsRewritten == 0,
                "overwritten x7 entry save was rewritten") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*function) &&
                    countVaStartCalls(*function) == 0,
                "overwritten x7 entry save got vararg rewrite") &&
         expect(hasStoreToRegister(*function, regs.X[7]) &&
                    hasLoadFromRegister(*function, regs.X[7]) &&
                    frameStoreInRange(*function, frame, 120, 128),
                "overwritten x7 entry save stores reads or frame writes lost") &&
         verifyOk(module,
                  "module failed verifier after overwritten x7 test");
}

// 负例：序言保存区在保存后被其他 store 覆写，必须保守拒绝改写。
bool testAArch64SaveAreaOverwrittenAfterPrologueIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("aarch64-vararg-save-area-overwritten", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  AArch64TestRegisters regs = createAArch64TestRegisters(module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::InternalLinkage, "aarch64_save_area_overwritten",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *spEntry = loadRegister(builder, regs.Sp, "sp", "sp.entry");
  emitAArch64Saves(builder, module, frame, regs, /*fixedGp=*/4,
                   /*fixedFp=*/8, /*gpTop=*/128, /*vrTop=*/128);
  emitAArch64VaListFields(builder, module, frame, /*vaListOffset=*/8, spEntry,
                          spEntry, spEntry, /*grOffs=*/-32, /*vrOffs=*/0);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0),
                      emitFramePointer(builder, frame, 104));
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeVarArgRewriteSummary summary =
      notdec::bin2llvm::runNativeVarArgRewrite(module);
  return expect(summary.FunctionsDetected == 0,
                "overwritten save area was detected as vararg") &&
         expect(summary.FunctionsRewritten == 0,
                "overwritten save area was rewritten") &&
         expect(!notdec::bin2llvm::isNativeVarArgFunction(*function) &&
                    countVaStartCalls(*function) == 0,
                "overwritten save area got vararg rewrite") &&
         expect(frameStoreInRange(*function, frame, 96, 128) &&
                    frameStoreInRange(*function, frame, 8, 40),
                "overwritten save area stores were unexpectedly removed") &&
         verifyOk(module,
                  "module failed verifier after overwritten save area test");
}

bool testAArch64FoldedGrTopLoadBeforeFields1IsSkipped() {
  return checkAArch64FoldedSingleGpVaArgRejected(
      /*emitFoldedLoad=*/true, /*emitExtraStateLoad=*/false,
      /*emitVaListEscapeCall=*/false, "gr-top-load-before-fields1",
      /*unfoldedViaGrTop=*/true, AArch64FoldedX2StoreMode::None,
      /*grTopLoadBeforeFields1=*/true);
}

bool testAArch64FoldedAddressStoreAliasedByGepIsSkipped() {
  return checkAArch64FoldedSingleGpVaArgRejected(
      /*emitFoldedLoad=*/true, /*emitExtraStateLoad=*/false,
      /*emitVaListEscapeCall=*/false, "gr-top-minus8-offset-gep-alias",
      /*unfoldedViaGrTop=*/true,
      AArch64FoldedX2StoreMode::OffsetGepAliasOverwrite);
}

} // namespace

int main() {
  bool ok = true;
  ok &= testI386NativeFrameOutgoingVarArgPrefixIsBound();
  ok &= testI386NativeFrameOutgoingFloatVarArgIsWidened();
  ok &= testI386StackPointerSummaryOutgoingVarArgPrefixIsBound();
  ok &= testKnownVarArgExternalInfersDefinedAbiInputs();
  ok &= testKnownVarArgFixedOnlyCallDoesNotReadTail();
  ok &= testKnownVarArgCallsitesKeepIndependentArities();
  ok &= testKnownVarArgDoesNotReuseStaleCallerSavedTail();
  ok &= testKnownVarArgUsesSseCountForFloatTail();
  ok &= testKnownVarArgCrossRegisterEntryCopyReachesTailE2E();
  ok &= testCrossFunctionVarArgEntryCopyForwardsCallerRegisterE2E();
  ok &= testMultiLevelCrossFunctionVarArgEntryCopyForwardsCallerRegisterE2E();
  ok &= testKnownVarArgNarrowFrameCopyReachesFcntlE2E();
  ok &= testKnownVarArgMidRegisterEntryCopyReachesTailE2E();
  ok &= testKnownVarArgForwardedEntryArgTailE2E();
  ok &= testKnownVarArgUntouchedEntryTailStaysTwoArgsE2E();
  ok &= testKnownVarArgZeroTailKeepsConstantZero();
  ok &= testKnownVarArgUnknownPhiTailUsesBareRead();
  ok &= testUnprovenVarArgSlotUsesBareRead();
  ok &= testNonX64VarArgUnknownPhiTailDoesNotUsePoisonHelper();
  ok &= testUnknownExternalArityUsesVarArgTail();
  ok &= testVarArgPrologueWithTwoInitsInDifferentBlocksIsRewritten();
  ok &= testVarArgPrologueWithTwoInitsInOneBlockIsRewritten();
  ok &= testVarArgPrologueWithTwoVaListObjectsIsRewritten();
  ok &= testVarArgPrologueWithConflictingInitsIsRejected();
  ok &= testVarArgPrologueAllowsFoldedGpAdvanceInSeparateBlock();
  ok &= testVarArgPrologueWithFoldedGpAdvanceInSameBlockIsRejected();
  ok &= testVarArgPrologueIgnoresCrossBlockGpOffsetBump();
  ok &= testVarArgProloguePrefersCandidateMatchingXmmSaveArea();
  ok &= testVarArgPrologueNoGpSavesWithUnrelatedSpillsAndXmmStores();
  ok &= testVarArgPrologueWithPeeledGpVaArgsRewritesToVaArg();
  ok &= testVarArgPrologueWithUnmatchedSaveAreaLoadIsRejected();
  ok &= testVarArgPrologueWithNoGpSavesIsRewritten();
  ok &= testVarArgProloguePackedGpFpWithGpAndXmmSavesIsRewritten();
  ok &= testVarArgProloguePackedGpFpWithNoGpSavesIsRewritten();
  ok &= testVarArgProloguePackedGpFpWithWrongFpOffsetIsRejected();
  ok &= testVarArgPrologueMixedPackedAndI32InitIsRejected();
  ok &= testVarArgPrologueWithSpillAndAlNoiseIsDetected();
  ok &= testVarArgPrologueWithSingleGpSaveIsDetected();
  ok &= testIntegerOnlyVarArgPrologueBecomesVaStart();
  ok &= testIntegerOnlyVarArgPrologueRejectsIncompleteTriple();
  ok &= testFullSysVOverflowScratchStoreIsRemoved();
  ok &= testFullSysVOverflowScratchExplicitReadIsKept();
  ok &= testVarArgPrologueBecomesVaStart();
  ok &= testManualVaArgDiamondBecomesVaArgInstruction();
  ok &= testRegisterPromotedVaArgLoopSharedJoinFoldsToVaArg();
  ok &= testRegisterPromotedVaArgLoopTailDuplicatedFoldsToVaArg();
  ok &= testRegisterPromotedVaArgLoopExitPhiNextFoldsToVaArg();
  ok &= testRegisterPromotedVaArgLoopWithEscapedOverflowIsRejected();
  ok &= testRegisterPromotedVaArgLoopReloadsRegSaveAreaFromVaList();
  ok &= testRegisterPromotedVaArgLoopWithSplitGpAndSplitOvfPhisFoldsToVaArg();
  ok &= testUnrolledOverflowVaArgChainFoldsToVaArg();
  ok &= testUnrolledOverflowVaArgChainPeeledStep0FoldsToVaArg();
  ok &= testUnrolledOverflowVaArgChainWithUnmatchedStackLoadIsRejected();
  ok &= testInternalVarArgCallsiteNarrowsIntegerAndZeroAlFloatSlots();
  ok &= testInternalVarArgCallsiteKeepsFloatSlotWhenAlNonZero();
  ok &= testInterfacePruningDropsUnusedInternalVarArgTail();
  ok &= testWin64O2RegisterVaStartIsRewritten();
  ok &= testWin64OdStackVaStartIsRewritten();
  ok &= testWin64FprintfVaStartIsRewritten();
  ok &= testWin64OrdinaryShadowReadbackIsNotVarArg();
  ok &= testWin64OrdinaryArg4AddressIsNotVarArg();
  ok &= testAArch64VersionEtcVarArgPrologueIsRewritten();
  ok &= testAArch64DbgPrintfVarArgPrologueIsRewritten();
  ok &= testAArch64VarArgRejectsIncompleteSaveArea();
  ok &= testAArch64VarArgRejectsGrOffsMismatch();
  ok &= testAArch64ShrunkStdargSaveAreaIsRewritten();
  ok &= testAArch64ShrunkSaveAreaRejectsNonContiguousRegs();
  ok &= testAArch64FoldedSingleGpVaArgIsRewritten();
  ok &= testAArch64FoldedSingleGpVaArgViaGrTopLoadIsRewritten();
  ok &= testAArch64FoldedSingleGpViaGrTopWithDeadX2StoreIsRewritten();
  ok &= testAArch64FoldedSingleGpViaGrTopWithUncoveredX2StoreIsSkipped();
  ok &= testAArch64FoldedZeroOffsWithoutMatchingLoadIsSkipped();
  ok &= testAArch64VaListFieldsOutOfOrderIsRewritten();
  ok &= testAArch64UnrelatedAdjacentI32ZeroStoresAreIgnored();
  ok &= testAArch64FixedGpPureStackVarArgIsRewritten();
  ok &= testAArch64ScratchX0StoreBeforeReturnIsKept();
  ok &= testAArch64ScratchX0StoreBeforeCallIsKept();
  ok &= testAArch64OverwrittenX7EntrySaveIsRejected();
  ok &= testAArch64SaveAreaOverwrittenAfterPrologueIsRejected();
  ok &= testAArch64FoldedGrTopLoadBeforeFields1IsSkipped();
  ok &= testAArch64FoldedAddressStoreAliasedByGepIsSkipped();
  return ok ? 0 : 1;
}
