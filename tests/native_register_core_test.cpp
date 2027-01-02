#include "RegisterTestHarness.h"

namespace {

bool testX87Fp80StoreStillFeedsRange() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-x87-fp80-store", context);
  attachTestAbi(module);

  llvm::GlobalVariable *st0 = createRegisterGlobal(
      module, "ST0", llvm::Type::getIntNTy(context, 80), 0x1100, 10);
  auto *inputGlobal = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "x87_fp80_in");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getIntNTy(context, 80), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "x87_fp80_sink");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "x87_fp80_store", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *inVal =
      builder.CreateLoad(llvm::Type::getInt64Ty(context), inputGlobal, "in");
  llvm::Value *value =
      builder.CreateSIToFP(inVal, llvm::Type::getX86_FP80Ty(context), "fp80");
  builder.CreateStore(value, st0);
  builder.CreateRetVoid();

  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "x87_fp80_store_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "caller_entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(function->getFunctionType(), function);
  llvm::LoadInst *st0Load =
      callerBuilder.CreateLoad(llvm::Type::getIntNTy(context, 80), st0);
  st0Load->setMetadata("notdec.register.access",
                       registerAccessMetadata(context, "ST0"));
  callerBuilder.CreateStore(st0Load, sink);
  callerBuilder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("x87_fp80_store");
  return expect(rewritten != nullptr, "x87 fp80 store function missing") &&
         expect(rewritten->getReturnType()->isX86_FP80Ty(),
                "x86_fp80 ST0 store was not recovered as a return slot") &&
         expect(!moduleHasUsedFunctionNamed(module, "notdec.unknown.i80"),
                "x86_fp80 store into the i80 ST0 global was dropped") &&
         verifyOk(module, "module failed verifier after x87 fp80 store test");
}

bool testX87WindowShiftLoadFollowsRangeState() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-x87-window-shift-load", context);
  attachTestAbi(module);

  llvm::Type *int80 = llvm::Type::getIntNTy(context, 80);
  llvm::Type *fp80 = llvm::Type::getX86_FP80Ty(context);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", int80, 0x1100, 10);
  llvm::GlobalVariable *st1 =
      createRegisterGlobal(module, "ST1", int80, 0x1110, 10);
  auto *inputGlobal = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "x87_shift_in");

  llvm::Function *push = notdec::bin2llvm::getOrInsertNativeX87Intrinsic(
      module, "notdec.x87.push", llvm::Type::getVoidTy(context), {fp80},
      false);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "x87_window_shift_load", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *inVal =
      builder.CreateLoad(llvm::Type::getInt64Ty(context), inputGlobal, "in");

  auto newSt0Value = [&](llvm::StringRef name) {
    return builder.CreateBitCast(builder.CreateSIToFP(inVal, fp80, name), int80,
                                 name + ".bits");
  };
  auto shiftStore = [&](llvm::GlobalVariable *target, llvm::Value *value,
                        llvm::StringRef name) {
    llvm::StoreInst *store = builder.CreateStore(value, target);
    store->setMetadata("notdec.register.access",
                       registerAccessMetadata(context, name.str(), 10));
  };

  llvm::Value *old0 = builder.CreateLoad(int80, st0, "old0");
  llvm::Value *old1 = builder.CreateLoad(int80, st1, "old1");
  llvm::Value *v1 = newSt0Value("v1");
  shiftStore(st0, v1, "ST0");
  shiftStore(st1, old0, "ST1");
  builder.CreateCall(push, {builder.CreateBitCast(old1, fp80, "old1.fp80")});

  llvm::Value *prev0 = builder.CreateLoad(int80, st0, "prev0");
  llvm::Value *prev1 = builder.CreateLoad(int80, st1, "prev1");
  llvm::Value *v2 = newSt0Value("v2");
  shiftStore(st0, v2, "ST0");
  shiftStore(st1, prev0, "ST1");
  builder.CreateCall(push, {builder.CreateBitCast(prev1, fp80, "prev1.fp80")});

  llvm::LoadInst *shifted = builder.CreateLoad(fp80, st1, "shifted");
  shifted->setMetadata("notdec.x87.window.shift", llvm::MDNode::get(context, {}));
  llvm::Value *prev0b = builder.CreateLoad(int80, st0, "prev0b");
  llvm::Value *v3 = newSt0Value("v3");
  shiftStore(st0, v3, "ST0");
  shiftStore(st1, prev0b, "ST1");
  builder.CreateCall(push, {shifted});
  builder.CreateRetVoid();

  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "x87_window_shift_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "caller_entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(function->getFunctionType(), function);
  callerBuilder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("x87_window_shift_load");
  if (rewritten == nullptr) {
    return expect(false, "x87 window shift function was removed");
  }

  std::vector<llvm::Value *> pushArgs;
  for (llvm::BasicBlock &block : *rewritten) {
    for (llvm::Instruction &inst : block) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName() == "notdec.x87.push") {
        pushArgs.push_back(call->getArgOperand(0));
      }
    }
  }

  uint32_t st1Loads = countLoadsFromGlobal(*rewritten, st1);

  return expect(pushArgs.size() == 3,
                "x87 window shift pushes were not preserved") &&
         expect(st1Loads <= 1,
                "x87 window shift read re-reads the @ST1 global more than once") &&
         verifyOk(module,
                  "module failed verifier after x87 window shift load test");
}

bool testRegisterPointerPhiLoadIsCanonicalized() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-register-pointer-phi-load", context);
  attachTestAbiWithInputs(module, {"R12", "R13"});
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  auto *condGlobal = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "phi_ptr_cond");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "register_pointer_phi_load", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condGlobal, "cond");
  builder.CreateCondBr(cond, left, right);
  builder.SetInsertPoint(left);
  builder.CreateBr(join);
  builder.SetInsertPoint(right);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(llvm::PointerType::get(context, 0), 2, "reg.ptr");
  pointerPhi->addIncoming(r12, left);
  pointerPhi->addIncoming(r13, right);
  llvm::LoadInst *loaded =
      builder.CreateLoad(llvm::Type::getInt64Ty(context), pointerPhi, "merged");
  loaded->setMetadata("notdec.register.access",
                      registerAccessMetadata(context, "R12"));
  builder.CreateRet(loaded);

  runThreePhaseRegisterElimination(module);
  function = module.getFunction("register_pointer_phi_load");
  return expect(function != nullptr, "register pointer PHI function missing") &&
         expect(!hasLoadFromPhiPointer(*function),
                "register pointer PHI load remained after local SSA") &&
         verifyOk(
             module,
             "module failed verifier after register pointer PHI load test");
}

bool testFsOffsetPreservedAcrossExternalCall() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-fs-offset-preserve", context);
  attachTestAbi(module);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *condGlobal = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "fs_cond");

  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "unknown_external", module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "fs_preserved", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condGlobal, "cond");
  builder.CreateCondBr(cond, left, right);
  builder.SetInsertPoint(left);
  llvm::LoadInst *direct =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_direct");
  (void)direct;
  builder.CreateBr(join);
  builder.SetInsertPoint(right);
  builder.CreateCall(voidType, external);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  llvm::LoadInst *merged =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_merged");
  builder.CreateRet(merged);

  runThreePhaseRegisterElimination(module);
  function = module.getFunction("fs_preserved");
  return expect(function != nullptr, "fs_preserved function missing") &&
         expect(!moduleHasUsedFunctionNamed(module, "notdec.unknown.i64"),
                "external call clobbered FS_OFFSET into unknown") &&
         expect(countLoadsFromGlobal(*function, fsOffset) <= 1,
                "FS_OFFSET was reloaded instead of preserved across call") &&
         verifyOk(module,
                  "module failed verifier after FS_OFFSET preserve test");
}

bool testExternalPrototypeJsonOverridesInferredArity() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-external-json-priority", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI"});

  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "json_known_external", module);
  llvm::Function *function =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "json_known_external_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(rsi->getValueType(), 2),
                "RSI");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  llvm::SmallString<128> jsonPath;
  int jsonFd = -1;
  std::error_code error = llvm::sys::fs::createTemporaryFile(
      "notdec-external-prototype", "json", jsonFd, jsonPath);
  if (error) {
    std::cerr << "failed to create external prototype JSON: " << error.message()
              << '\n';
    return false;
  }
  {
    llvm::raw_fd_ostream json(jsonFd, true);
    json << R"({"json_known_external":{"return":"void","fixed_args":1}})";
  }

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.ExternalPrototypesJsonPath = jsonPath.str().str();
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.ExternalPrototypesJsonPath = jsonPath.str().str();
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  (void)llvm::sys::fs::remove(jsonPath);

  llvm::Function *rewritten = module.getFunction("json_known_external");
  return expect(rewritten != nullptr,
                "JSON prototype external callee missing") &&
         expect(rewritten->arg_size() == 1,
                "callsite inference overrode JSON prototype arity") &&
         verifyOk(module,
                  "module failed verifier after JSON prototype priority test");
}

bool testExternalPrototypeJsonMultiRegisterReturns() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-external-multi-return", context);
  {
    notdec::bin2llvm::NativeAbiSpec abi;
    abi.PrototypeName = "__multi_return_test";
    abi.StackPointerRegister = "RSP";
    abi.StackPointerSpace = "register";
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = "RDI";
    abi.Inputs.push_back(input);
    auto addOutput = [&](llvm::StringRef name, uint32_t maxSize) {
      notdec::bin2llvm::NativeAbiParamEntry output;
      output.MinSize = 1;
      output.MaxSize = maxSize;
      output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
      output.Storage.Name = name.str();
      abi.Outputs.push_back(output);
      notdec::bin2llvm::NativeAbiEffect killed;
      killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
      killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
      killed.Storage.Name = name.str();
      abi.Effects.push_back(killed);
    };
    addOutput("RAX", 8);
    addOutput("XMM0", 16);
    for (llvm::StringRef name : {"RBX", "RBP"}) {
      notdec::bin2llvm::NativeAbiEffect unaffected;
      unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
      unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
      unaffected.Storage.Name = name.str();
      abi.Effects.push_back(unaffected);
    }
    notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
  }

  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *xmm0 = createRegisterGlobal(
      module, "XMM0", llvm::IntegerType::get(context, 128), 0, 16);
  auto *sinkType = llvm::IntegerType::get(context, 128);
  auto *sink = new llvm::GlobalVariable(
      module, sinkType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multi_ret_sink");

  auto *calleeType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "json_multi_ret", module);
  llvm::Function *caller =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "json_multi_ret_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 1),
                "RDI");
  builder.CreateCall(calleeType, callee);
  llvm::Value *low = loadRegister(builder, rax, "RAX", "low");
  llvm::Value *high = loadRegister(builder, xmm0, "XMM0", "high");
  llvm::Value *combined = builder.CreateOr(
      builder.CreateZExt(low, sinkType, "low.wide"), high, "combined");
  builder.CreateStore(combined, sink);
  builder.CreateRetVoid();

  llvm::SmallString<128> jsonPath;
  int jsonFd = -1;
  std::error_code error = llvm::sys::fs::createTemporaryFile(
      "notdec-external-multi-return", "json", jsonFd, jsonPath);
  if (error) {
    std::cerr << "failed to create multi-return prototype JSON: "
              << error.message() << '\n';
    return false;
  }
  {
    llvm::raw_fd_ostream json(jsonFd, true);
    json << R"({"json_multi_ret":{"params":["i64"],"returns":[)"
            R"({"register":"RAX","width":64},{"register":"XMM0","width":128}]}})";
  }

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.ExternalPrototypesJsonPath = jsonPath.str().str();
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.ExternalPrototypesJsonPath = jsonPath.str().str();
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  (void)llvm::sys::fs::remove(jsonPath);

  llvm::Function *rewritten = module.getFunction("json_multi_ret");
  bool callHasTwoReturns = false;
  llvm::Function *rewrittenCaller =
      module.getFunction("json_multi_ret_caller");
  if (rewrittenCaller == nullptr) {
    return false;
  }
  for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (call->getCalledFunction() == rewritten) {
        auto *structType = llvm::dyn_cast<llvm::StructType>(call->getType());
        callHasTwoReturns = structType != nullptr &&
                            structType->getNumElements() == 2 &&
                            structType->getElementType(0)->isIntegerTy(64) &&
                            structType->getElementType(1)->isIntegerTy(128);
      }
    }
  }
  return expect(rewritten != nullptr, "multi-return callee missing") &&
         expect(rewritten->arg_size() == 1,
                "multi-return prototype lost its parameter") &&
         expect(callHasTwoReturns,
                "multi-return prototype did not produce a 2-value return") &&
         verifyOk(module, "module failed verifier after multi-return test");
}

bool testPinnedSignatureOverridesInference() {
  llvm::LLVMContext context;
  llvm::Module module("pinned-signature", context);
  attachTestAbiWithInputs(module, {"RDI"});

  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pinned_target", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = loadRegister(builder, rdi, "RDI", "in");
  storeRegister(builder, rax, value, "RAX");
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Params.emplace();
  pin.Params->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 32});
  pin.Returns.emplace();
  pin.Returns->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RAX", 32});
  rewriteOpts.PinnedSignatures.emplace("pinned_target", pin);
  runThreePhaseRegisterElimination(module, {}, rewriteOpts);

  llvm::Function *rewritten = module.getFunction("pinned_target");
  return expect(rewritten != nullptr, "pinned function missing") &&
         expect(rewritten->getReturnType()->isIntegerTy(32),
                "pinned return width was not applied") &&
         expect(rewritten->arg_size() == 1 &&
                    rewritten->getArg(0)->getType()->isIntegerTy(32),
                "pinned parameter width was not applied") &&
         verifyOk(module, "module failed verifier after pinned signature test");
}

bool testExternalPrototypeJsonOverlaysDefaultNoReturn() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-external-json-overlay-noreturn", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  auto *exitType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt64Ty(context)}, false);
  llvm::Function *exit = llvm::Function::Create(
      exitType, llvm::GlobalValue::ExternalLinkage, "exit", module);

  auto *type = llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "json_overlay_keeps_exit", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(
      exitType, exit,
      {llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1)});
  llvm::LoadInst *loaded = loadRegister(builder, rax, "RAX", "unreachable_rax");
  builder.CreateRet(loaded);

  llvm::SmallString<128> jsonPath;
  int jsonFd = -1;
  std::error_code error = llvm::sys::fs::createTemporaryFile(
      "notdec-external-prototype-overlay", "json", jsonFd, jsonPath);
  if (error) {
    std::cerr << "failed to create external prototype JSON: " << error.message()
              << '\n';
    return false;
  }
  {
    llvm::raw_fd_ostream json(jsonFd, true);
    json << R"({"json_known_external":{"return":"void","fixed_args":0}})";
  }

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.ExternalPrototypesJsonPath = jsonPath.str().str();
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.ExternalPrototypesJsonPath = jsonPath.str().str();
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  (void)llvm::sys::fs::remove(jsonPath);

  function = module.getFunction("json_overlay_keeps_exit");
  return expect(function != nullptr, "overlay noreturn function missing") &&
         expect(blockEndsWithUnreachable(*function, "entry"),
                "default exit noreturn was not preserved under JSON overlay") &&
         verifyOk(module, "module failed verifier after JSON overlay noreturn");
}

bool testKnownPowUsesFloatAbiSlots() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-pow-float-abi", context);
  attachTestFloatAbi(module, 2);

  llvm::Type *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 4608, 64);
  llvm::GlobalVariable *zmm1 =
      createRegisterGlobal(module, "ZMM1", zmmType, 4672, 64);

  auto *oldPowType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *powFunction = llvm::Function::Create(
      oldPowType, llvm::GlobalValue::ExternalLinkage, "pow", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "pow_float_slots", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, zmm0, llvm::ConstantInt::get(zmmType, 1), "ZMM0");
  storeRegister(builder, zmm1, llvm::ConstantInt::get(zmmType, 2), "ZMM1");
  builder.CreateCall(oldPowType, powFunction);
  llvm::Value *powBits =
      builder.CreateTrunc(loadRegister(builder, zmm0, "ZMM0", "pow.after"),
                          llvm::Type::getInt64Ty(context));
  builder.CreateRet(powBits);

  auto summary = runThreePhaseRegisterElimination(module);
  function = module.getFunction("pow_float_slots");
  llvm::CallInst *powCall = nullptr;
  unsigned zmmStores = 0;
  if (function != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
        if (call->getCalledFunction() != nullptr &&
            call->getCalledFunction()->getName() == "pow") {
          powCall = call;
        }
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand()->stripPointerCasts() == zmm0 ||
            store->getPointerOperand()->stripPointerCasts() == zmm1) {
          ++zmmStores;
        }
      }
    }
  }

  return expect(powCall != nullptr, "pow call missing after rewrite") &&
         expect(powCall->getType()->isDoubleTy(),
                "pow return type was not rewritten to double") &&
         expect(powCall->arg_size() == 2,
                "pow did not receive two float ABI arguments") &&
         expect(powCall->getArgOperand(0)->getType()->isDoubleTy() &&
                    powCall->getArgOperand(1)->getType()->isDoubleTy(),
                "pow arguments were not rewritten to double") &&
         expect(zmmStores == 0, "pow ABI ZMM argument stores remained") &&
         expect(summary.CallsRewritten >= 1,
                "pow call was not counted as rewritten") &&
         verifyOk(module, "module failed verifier after pow ABI rewrite test");
}

bool testKnownUnaryLibmUsesFloatAbiSlots() {
  const std::vector<std::string> callees = {
      "cos",   "sin",   "tan",   "acos",  "asin",  "atan",  "exp",
      "exp2",  "expm1", "log",   "log10", "log1p", "log2",  "sqrt",
      "cbrt",  "ceil",  "floor", "trunc", "round", "rint",  "nearbyint",
      "fabs",  "sinh",  "cosh",  "tanh",  "asinh", "acosh", "atanh",
      "erf",   "erfc",  "tgamma","lgamma",
  };
  bool ok = true;
  for (const std::string &calleeName : callees) {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-libm-" + calleeName, context);
    attachTestFloatAbi(module, 1);

    llvm::Type *zmmType = llvm::IntegerType::get(context, 512);
    llvm::GlobalVariable *zmm0 =
        createRegisterGlobal(module, "ZMM0", zmmType, 4608, 64);
    auto *inputGlobal = new llvm::GlobalVariable(
        module, zmmType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "libm_in");
    auto *sink = new llvm::GlobalVariable(
        module, llvm::Type::getInt64Ty(context), false,
        llvm::GlobalValue::ExternalLinkage, nullptr, "libm_sink");

    auto *oldCalleeType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *callee = llvm::Function::Create(
        oldCalleeType, llvm::GlobalValue::ExternalLinkage, calleeName, module);
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *function =
        llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                               calleeName + "_float_slots", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *inVal = builder.CreateLoad(zmmType, inputGlobal, "in");
    storeRegister(builder, zmm0, inVal, "ZMM0");
    builder.CreateCall(oldCalleeType, callee);
    llvm::Value *bits =
        builder.CreateTrunc(loadRegister(builder, zmm0, "ZMM0", "libm.after"),
                            llvm::Type::getInt64Ty(context));
    builder.CreateStore(bits, sink);
    builder.CreateRetVoid();

    auto summary = runThreePhaseRegisterElimination(module);
    function = module.getFunction(calleeName + "_float_slots");
    llvm::CallInst *rewrittenCall = nullptr;
    unsigned zmmStores = 0;
    if (function != nullptr) {
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
          if (call->getCalledFunction() != nullptr &&
              (call->getCalledFunction()->getName() == calleeName ||
               call->getCalledFunction()->getName().starts_with(
                   "llvm." + calleeName + "."))) {
            rewrittenCall = call;
          }
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          if (store->getPointerOperand()->stripPointerCasts() == zmm0) {
            ++zmmStores;
          }
        }
      }
    }

    std::string prefix = calleeName + ": ";
    ok &= expect(rewrittenCall != nullptr,
                 (prefix + "call missing after rewrite").c_str());
    if (rewrittenCall != nullptr) {
      ok &= expect(rewrittenCall->getType()->isDoubleTy(),
                   (prefix + "return type was not double").c_str());
      ok &= expect(rewrittenCall->arg_size() == 1,
                   (prefix + "did not receive one argument").c_str());
      ok &= expect(rewrittenCall->getArgOperand(0)->getType()->isDoubleTy(),
                   (prefix + "argument was not double").c_str());
    }
    ok &= expect(zmmStores == 0,
                 (prefix + "ABI ZMM argument store remained").c_str());
    ok &= expect(summary.CallsRewritten >= 1,
                 (prefix + "call was not counted as rewritten").c_str());
    ok &= verifyOk(module, (prefix + "module failed verifier").c_str());
  }
  return ok;
}

bool testFinalCleanupDropsDeadRegisterGlobalsAndSummaryMetadata() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-clean", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "final_cleanup_clean", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = llvm::ConstantInt::get(rdi->getValueType(), 17);
  storeRegister(builder, rdi, value, "RDI");
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  function = module.getFunction("final_cleanup_clean");
  bool hadMetadata =
      function != nullptr && functionHasAnyRegisterSummaryMetadata(*function);
  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  return expect(hadMetadata,
                "three-phase pipeline did not attach summary metadata") &&
         expect(module.getGlobalVariable("RDI") == nullptr,
                "dead RDI global remained after final cleanup") &&
         expect(!functionHasAnyRegisterSummaryMetadata(*function),
                "register summary metadata remained on clean function") &&
         expect(cleanup.FunctionMetadataCleared >= 1,
                "final cleanup did not count cleared metadata") &&
         expect(cleanup.RemainingRegisterAccesses == 0,
                "final cleanup reported register residue in clean module") &&
         verifyOk(module, "module failed verifier after final cleanup test");
}

bool testExternalPrototypeJsonAcceptsLongDouble() {
  llvm::SmallString<128> jsonPath;
  int jsonFd = -1;
  std::error_code error = llvm::sys::fs::createTemporaryFile(
      "notdec-external-long-double-prototype", "json", jsonFd, jsonPath);
  if (error) {
    std::cerr << "failed to create long double prototype JSON: "
              << error.message() << '\n';
    return false;
  }
  {
    llvm::raw_fd_ostream json(jsonFd, true);
    json << R"({"json_sqrtl":{"params":["long_double"],"return":"long_double"}})";
  }

  std::string errorMessage;
  std::optional<notdec::bin2llvm::NativeExternalPrototypeMap> prototypes =
      notdec::bin2llvm::loadNativeExternalPrototypesJson(jsonPath,
                                                         errorMessage);
  (void)llvm::sys::fs::remove(jsonPath);
  if (!prototypes) {
    std::cerr << "failed to parse long double prototype JSON: " << errorMessage
              << '\n';
    return false;
  }

  const notdec::bin2llvm::NativeExternalPrototype *prototype =
      notdec::bin2llvm::lookupNativeExternalPrototype(*prototypes,
                                                      "json_sqrtl");
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  return expect(prototype != nullptr,
                "long double JSON prototype was not loaded") &&
         expect(prototype->FixedArgs == 1 &&
                    prototype->TypedParams ==
                        std::vector<ValueType>{ValueType::LongDouble},
                "long double JSON parameter was not parsed") &&
         expect(prototype->TypedReturn == ValueType::LongDouble,
                "long double JSON return was not parsed");
}

bool testExternalPrototypeJsonAcceptsVector128() {
  llvm::SmallString<128> jsonPath;
  int jsonFd = -1;
  std::error_code error = llvm::sys::fs::createTemporaryFile(
      "notdec-external-vector128-prototype", "json", jsonFd, jsonPath);
  if (error) {
    std::cerr << "failed to create vector128 prototype JSON: "
              << error.message() << '\n';
    return false;
  }
  {
    llvm::raw_fd_ostream json(jsonFd, true);
    json << R"({"json_get128":{"fixed_args":1,"return":"xmm128"}})";
  }

  std::string errorMessage;
  std::optional<notdec::bin2llvm::NativeExternalPrototypeMap> prototypes =
      notdec::bin2llvm::loadNativeExternalPrototypesJson(jsonPath,
                                                         errorMessage);
  (void)llvm::sys::fs::remove(jsonPath);
  if (!prototypes) {
    std::cerr << "failed to parse vector128 prototype JSON: " << errorMessage
              << '\n';
    return false;
  }

  const notdec::bin2llvm::NativeExternalPrototype *prototype =
      notdec::bin2llvm::lookupNativeExternalPrototype(*prototypes,
                                                      "json_get128");
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  return expect(prototype != nullptr,
                "vector128 JSON prototype was not loaded") &&
         expect(prototype->FixedArgs == 1,
                "vector128 JSON prototype lost fixed_args") &&
         expect(prototype->TypedReturn == ValueType::Vector128,
                "vector128 JSON return was not parsed");
}

// 内置标准库原型：C99 <math.h> 的纯浮点函数没有整数形参，浮点返回只走
// XMM0/ST0。缺这些原型时调用点会把无关的整数寄存器算成"参数证据"，
// 每次调用后都落一条虚假的 call_effect_read（hexx64 的 FUN_326470 有 12 条）。

// 内置标准库原型：C99 <math.h> 的纯浮点函数没有整数形参，浮点返回只走
// XMM0/ST0。缺这些原型时调用点会把无关的整数寄存器算成"参数证据"，
// 每次调用后都落一条虚假的 call_effect_read（hexx64 的 FUN_326470 有 12 条）。
bool testBuiltinMathExternalPrototypes() {
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  const notdec::bin2llvm::NativeExternalPrototype *floorPrototype =
      notdec::bin2llvm::lookupNativeExternalPrototype(prototypes, "floor");
  const notdec::bin2llvm::NativeExternalPrototype *powPrototype =
      notdec::bin2llvm::lookupNativeExternalPrototype(prototypes, "pow");
  const notdec::bin2llvm::NativeExternalPrototype *floorfPrototype =
      notdec::bin2llvm::lookupNativeExternalPrototype(prototypes, "floorf");
  return expect(floorPrototype != nullptr,
                "builtin floor prototype is missing") &&
         expect(floorPrototype != nullptr &&
                    floorPrototype->TypedParams ==
                        std::vector<ValueType>{ValueType::Double} &&
                    floorPrototype->FixedArgs == 0,
                "builtin floor prototype should take one double and no "
                "integer argument") &&
         expect(floorPrototype != nullptr &&
                    floorPrototype->TypedReturn == ValueType::Double,
                "builtin floor prototype should return double") &&
         expect(powPrototype != nullptr &&
                    powPrototype->TypedParams ==
                        std::vector<ValueType>{ValueType::Double,
                                               ValueType::Double},
                "builtin pow prototype should take two doubles") &&
         expect(floorfPrototype != nullptr &&
                    floorfPrototype->TypedParams ==
                        std::vector<ValueType>{ValueType::Float} &&
                    floorfPrototype->TypedReturn == ValueType::Float,
                "builtin floorf prototype should take and return float");
}

bool testBuiltinLibcPrototypeTableGaps() {
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  auto lookup = [&](const char *name) {
    return notdec::bin2llvm::lookupNativeExternalPrototype(prototypes, name);
  };
  const auto *errorPrototype = lookup("error");
  const auto *errorAtLinePrototype = lookup("error_at_line");
  const auto *warnPrototype = lookup("warn");
  const auto *errPrototype = lookup("err");
  const auto *gettextPrototype = lookup("gettext");
  const auto *ngettextPrototype = lookup("ngettext");
  const auto *fnmatchPrototype = lookup("fnmatch");
  const auto *openatPrototype = lookup("openat");
  const auto *fstatatPrototype = lookup("fstatat");
  const auto *iconvOpenPrototype = lookup("iconv_open");
  const auto *iconvPrototype = lookup("iconv");
  const auto *iconvClosePrototype = lookup("iconv_close");
  const auto *mbrtowcPrototype = lookup("mbrtowc");
  const auto *wcwidthPrototype = lookup("wcwidth");
  const auto *regfreePrototype = lookup("regfree");
  return expect(errorPrototype != nullptr && errorPrototype->FixedArgs == 3 &&
                    errorPrototype->VarArg && !errorPrototype->NoReturn &&
                    errorPrototype->MaxReturnRegisters == 1,
                "builtin error prototype should be 3-fixed-arg vararg, "
                "not noreturn, with no return registers") &&
         expect(errorAtLinePrototype != nullptr &&
                    errorAtLinePrototype->FixedArgs == 5 &&
                    errorAtLinePrototype->VarArg &&
                    !errorAtLinePrototype->NoReturn &&
                    errorAtLinePrototype->MaxReturnRegisters == 1,
                "builtin error_at_line prototype should be 5-fixed-arg "
                "vararg, not noreturn, with no return registers") &&
         expect(warnPrototype != nullptr && warnPrototype->FixedArgs == 1 &&
                    warnPrototype->VarArg &&
                    warnPrototype->MaxReturnRegisters == 0,
                "builtin warn prototype should be 1-fixed-arg vararg with "
                "no return registers") &&
         expect(errPrototype != nullptr && errPrototype->FixedArgs == 1 &&
                    errPrototype->VarArg && errPrototype->NoReturn &&
                    errPrototype->MaxReturnRegisters == 0,
                "builtin err prototype should be 1-fixed-arg vararg "
                "noreturn with no return registers") &&
         expect(gettextPrototype != nullptr &&
                    gettextPrototype->FixedArgs == 1 &&
                    gettextPrototype->TypedReturn == ValueType::PointerSized,
                "builtin gettext prototype should take 1 arg and return "
                "pointer-sized") &&
         expect(ngettextPrototype != nullptr &&
                    ngettextPrototype->FixedArgs == 3 &&
                    ngettextPrototype->TypedReturn == ValueType::PointerSized,
                "builtin ngettext prototype should take 3 args and return "
                "pointer-sized") &&
         expect(fnmatchPrototype != nullptr &&
                    fnmatchPrototype->FixedArgs == 3 &&
                    fnmatchPrototype->TypedReturn == ValueType::I32,
                "builtin fnmatch prototype should take 3 args and return i32") &&
         expect(openatPrototype != nullptr && openatPrototype->FixedArgs == 3 &&
                    openatPrototype->VarArg && openatPrototype->MaxArgs == 4 &&
                    openatPrototype->TypedReturn == ValueType::I32,
                "builtin openat prototype should be 3-fixed-arg vararg "
                "with MaxArgs==4 and return i32") &&
         expect(fstatatPrototype != nullptr &&
                    fstatatPrototype->FixedArgs == 4 &&
                    fstatatPrototype->TypedReturn == ValueType::I32,
                "builtin fstatat prototype should take 4 args and return i32") &&
         expect(iconvOpenPrototype != nullptr &&
                    iconvOpenPrototype->FixedArgs == 2 &&
                    iconvOpenPrototype->TypedReturn ==
                        ValueType::PointerSized,
                "builtin iconv_open prototype should take 2 args and return "
                "pointer-sized") &&
         expect(iconvPrototype != nullptr && iconvPrototype->FixedArgs == 5 &&
                    iconvPrototype->TypedReturn == ValueType::PointerSized,
                "builtin iconv prototype should take 5 args and return "
                "pointer-sized") &&
         expect(iconvClosePrototype != nullptr &&
                    iconvClosePrototype->FixedArgs == 1 &&
                    iconvClosePrototype->TypedReturn == ValueType::I32,
                "builtin iconv_close prototype should take 1 arg and return "
                "i32") &&
         expect(mbrtowcPrototype != nullptr &&
                    mbrtowcPrototype->FixedArgs == 4 &&
                    mbrtowcPrototype->TypedReturn == ValueType::PointerSized,
                "builtin mbrtowc prototype should take 4 args and return "
                "pointer-sized") &&
         expect(wcwidthPrototype != nullptr &&
                    wcwidthPrototype->FixedArgs == 1 &&
                    wcwidthPrototype->TypedReturn == ValueType::I32,
                "builtin wcwidth prototype should take 1 arg and return i32") &&
         expect(regfreePrototype != nullptr &&
                    regfreePrototype->MaxReturnRegisters == 0,
                "builtin regfree prototype should have no return registers");
}

using PrototypeValueType =
    notdec::bin2llvm::NativeExternalPrototype::ValueType;

// 联合 ABI：4 个浮点输入 + 6 个整数输入，XMM0/RAX 双输出。用于核对
// ldexp/frexp/modf/sincos 这类 int/float 混合参数原型的精确槽位。
void attachPrototypeSlotTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__prototype_slot_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";

  for (unsigned index = 0; index < 4; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 4;
    input.MaxSize = 8;
    input.MetaType = "float";
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = "XMM" + std::to_string(index) + "_Qa";
    abi.Inputs.push_back(input);
  }
  for (llvm::StringRef name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }

  notdec::bin2llvm::NativeAbiParamEntry floatOutput;
  floatOutput.MinSize = 4;
  floatOutput.MaxSize = 8;
  floatOutput.MetaType = "float";
  floatOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  floatOutput.Storage.Name = "XMM0_Qa";
  abi.Outputs.push_back(floatOutput);
  notdec::bin2llvm::NativeAbiParamEntry integerOutput;
  integerOutput.MinSize = 1;
  integerOutput.MaxSize = 8;
  integerOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  integerOutput.Storage.Name = "RAX";
  abi.Outputs.push_back(integerOutput);

  for (llvm::StringRef name : {"RAX", "XMM0", "XMM1", "XMM2", "XMM3"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name.str();
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

llvm::Type *prototypeSlotLlvmType(llvm::LLVMContext &context,
                                  const llvm::DataLayout &dataLayout,
                                  PrototypeValueType type) {
  using VT = PrototypeValueType;
  switch (type) {
  case VT::I8:
    return llvm::Type::getInt8Ty(context);
  case VT::I32:
    return llvm::Type::getInt32Ty(context);
  case VT::I64:
    return llvm::Type::getInt64Ty(context);
  case VT::PointerSized:
    return llvm::IntegerType::get(context, dataLayout.getPointerSizeInBits());
  case VT::Float:
    return llvm::Type::getFloatTy(context);
  case VT::Double:
    return llvm::Type::getDoubleTy(context);
  case VT::LongDouble:
    return llvm::Type::getX86_FP80Ty(context);
  case VT::Vector128:
    return llvm::IntegerType::get(context, 128);
  }
  return llvm::Type::getInt64Ty(context);
}

// 构造一个只写必要输入寄存器、调用声明为 void() 的外部函数的最小模块，
// 跑三阶段中的 LocalSSA + InterfaceRewrite，断言被重写出的精确参数槽位：
// 浮点参数依次走 XMM0..、整数/指针参数依次走 RDI/RSI..，未用到的输入
// 寄存器（如 towlower 的 RSI）不得出现寄存器读。
bool runPrototypeSlotRewriteCase(
    const char *calleeName,
    const std::vector<PrototypeValueType> &expectedParams,
    std::optional<PrototypeValueType> expectedReturn) {
  using VT = PrototypeValueType;
  llvm::LLVMContext context;
  llvm::Module module((std::string("prototype-slot-") + calleeName).c_str(),
                      context);
  module.setDataLayout("e-p:64:64");
  attachPrototypeSlotTestAbi(module);

  llvm::Type *zmmType = llvm::IntegerType::get(context, 512);
  std::vector<llvm::GlobalVariable *> zmmRegisters;
  for (unsigned index = 0; index < 4; ++index) {
    zmmRegisters.push_back(createRegisterGlobal(
        module, "ZMM" + std::to_string(index), zmmType, 4608 + 64 * index, 64));
  }
  const std::vector<std::string> integerRegisterNames = {
      "RDI", "RSI", "RDX", "RCX", "R8", "R9"};
  std::vector<llvm::GlobalVariable *> integerRegisters;
  for (const std::string &name : integerRegisterNames) {
    integerRegisters.push_back(createRegisterGlobal(module, name));
  }
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");

  unsigned floatCount = 0;
  unsigned integerCount = 0;
  for (VT type : expectedParams) {
    if (type == VT::Float || type == VT::Double) {
      ++floatCount;
    } else {
      ++integerCount;
    }
  }

  auto *voidCalleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidCalleeType, llvm::GlobalValue::ExternalLinkage, calleeName, module);

  llvm::Type *callerReturnType =
      expectedReturn.has_value() ? llvm::Type::getInt64Ty(context)
                                 : llvm::Type::getVoidTy(context);
  auto *callerType = llvm::FunctionType::get(callerReturnType, {}, false);
  std::string callerName = std::string(calleeName) + "_slot_caller";
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, callerName, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  for (unsigned index = 0; index < floatCount; ++index) {
    storeRegister(builder, zmmRegisters[index],
                  llvm::ConstantInt::get(zmmType, index + 1),
                  "ZMM" + std::to_string(index));
  }
  for (unsigned index = 0; index < integerCount; ++index) {
    storeRegister(builder, integerRegisters[index],
                  llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                         index + 1),
                  integerRegisterNames[index]);
  }
  builder.CreateCall(voidCalleeType, callee);
  if (!expectedReturn.has_value()) {
    builder.CreateRetVoid();
  } else if (*expectedReturn == VT::Double ||
             *expectedReturn == VT::Float) {
    llvm::Value *bits = builder.CreateTrunc(
        loadRegister(builder, zmmRegisters[0], "ZMM0", "ret.bits"),
        llvm::Type::getInt64Ty(context));
    builder.CreateRet(bits);
  } else {
    llvm::Value *result = loadRegister(builder, rax, "RAX", "ret");
    builder.CreateRet(result);
  }

  runThreePhaseRegisterElimination(module);

  std::string prefix = std::string(calleeName) + ": ";
  llvm::Function *rewritten = module.getFunction(calleeName);
  llvm::Function *rewrittenCaller = module.getFunction(callerName);
  bool ok = true;
  ok &= expect(rewritten != nullptr && rewrittenCaller != nullptr,
               (prefix + "rewritten function missing").c_str());
  if (rewritten == nullptr || rewrittenCaller == nullptr) {
    return false;
  }

  llvm::Type *expectedReturnType =
      expectedReturn.has_value()
          ? prototypeSlotLlvmType(context, module.getDataLayout(),
                                  *expectedReturn)
          : llvm::Type::getVoidTy(context);
  std::vector<llvm::Type *> expectedParamTypes;
  for (VT type : expectedParams) {
    expectedParamTypes.push_back(
        prototypeSlotLlvmType(context, module.getDataLayout(), type));
  }
  llvm::FunctionType *expectedType = llvm::FunctionType::get(
      expectedReturnType, expectedParamTypes, false);
  ok &= expect(rewritten->getFunctionType() == expectedType,
               (prefix + "rewritten parameter/return slot type mismatch")
                   .c_str());

  llvm::CallInst *rewrittenCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (call->getCalledFunction() == rewritten) {
        rewrittenCall = call;
      }
    }
  }
  ok &= expect(rewrittenCall != nullptr,
               (prefix + "rewritten call missing").c_str());
  if (rewrittenCall != nullptr) {
    ok &= expect(rewrittenCall->arg_size() == expectedParams.size(),
                 (prefix + "call argument count mismatch").c_str());
    if (rewrittenCall->arg_size() == expectedParams.size()) {
      for (unsigned index = 0; index < expectedParams.size(); ++index) {
        ok &= expect(rewrittenCall->getArgOperand(index)->getType() ==
                         expectedParamTypes[index],
                     (prefix + "call argument slot type mismatch").c_str());
      }
    }
    ok &= expect(rewrittenCall->getType() == expectedReturnType,
                 (prefix + "call return slot type mismatch").c_str());
  }
  for (unsigned index = integerCount; index < integerRegisterNames.size();
       ++index) {
    ok &= expect(
        !hasRegisterLoad(*rewrittenCaller, integerRegisterNames[index]),
        (prefix + "unexpected register read from " +
         integerRegisterNames[index])
            .c_str());
  }
  return ok &&
         verifyOk(module,
                  (prefix + "module failed verifier after slot test").c_str());
}

bool testBuiltinC99AndPosixExternalPrototypes() {
  using VT = PrototypeValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  auto lookup = [&](const char *name) {
    return notdec::bin2llvm::lookupNativeExternalPrototype(prototypes, name);
  };
  struct ExpectedPrototype {
    const char *Name;
    unsigned FixedArgs;
    std::vector<VT> Params;
    std::optional<VT> Return;
    unsigned MaxReturnRegisters;
  };
  const ExpectedPrototype expected[] = {
      // <wctype.h>
      {"iswalnum", 1, {VT::I32}, VT::I32, 1},
      {"iswalpha", 1, {VT::I32}, VT::I32, 1},
      {"iswblank", 1, {VT::I32}, VT::I32, 1},
      {"iswdigit", 1, {VT::I32}, VT::I32, 1},
      {"iswgraph", 1, {VT::I32}, VT::I32, 1},
      {"iswlower", 1, {VT::I32}, VT::I32, 1},
      {"iswpunct", 1, {VT::I32}, VT::I32, 1},
      {"iswspace", 1, {VT::I32}, VT::I32, 1},
      {"iswupper", 1, {VT::I32}, VT::I32, 1},
      {"iswxdigit", 1, {VT::I32}, VT::I32, 1},
      {"towlower", 1, {VT::I32}, VT::I32, 1},
      {"towupper", 1, {VT::I32}, VT::I32, 1},
      {"wctype", 1, {VT::PointerSized}, VT::PointerSized, 1},
      {"iswctype", 2, {VT::I32, VT::PointerSized}, VT::I32, 1},
      {"wctrans", 1, {VT::PointerSized}, VT::PointerSized, 1},
      {"towctrans", 2, {VT::I32, VT::PointerSized}, VT::I32, 1},
      // <ctype.h>
      {"isalnum", 1, {VT::I32}, VT::I32, 1},
      {"isalpha", 1, {VT::I32}, VT::I32, 1},
      {"isblank", 1, {VT::I32}, VT::I32, 1},
      {"iscntrl", 1, {VT::I32}, VT::I32, 1},
      {"isdigit", 1, {VT::I32}, VT::I32, 1},
      {"isgraph", 1, {VT::I32}, VT::I32, 1},
      {"islower", 1, {VT::I32}, VT::I32, 1},
      {"isprint", 1, {VT::I32}, VT::I32, 1},
      {"ispunct", 1, {VT::I32}, VT::I32, 1},
      {"isspace", 1, {VT::I32}, VT::I32, 1},
      {"isupper", 1, {VT::I32}, VT::I32, 1},
      {"isxdigit", 1, {VT::I32}, VT::I32, 1},
      // <wchar.h>
      {"wcslen", 1, {VT::PointerSized}, VT::PointerSized, 1},
      {"wcschr", 2, {VT::PointerSized, VT::I32}, VT::PointerSized, 1},
      {"wcsrchr", 2, {VT::PointerSized, VT::I32}, VT::PointerSized, 1},
      {"wcscmp", 2, {VT::PointerSized, VT::PointerSized}, VT::I32, 1},
      {"wcsncmp",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::I32,
       1},
      {"wcscpy", 2, {VT::PointerSized, VT::PointerSized},
       VT::PointerSized, 1},
      {"wcsncpy",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::PointerSized,
       1},
      {"wcscat", 2, {VT::PointerSized, VT::PointerSized},
       VT::PointerSized, 1},
      {"wcsncat",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::PointerSized,
       1},
      {"wmemchr", 3, {VT::PointerSized, VT::I32, VT::PointerSized},
       VT::PointerSized, 1},
      {"wmemcmp",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::I32,
       1},
      {"wmemcpy",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::PointerSized,
       1},
      {"wmemmove",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::PointerSized,
       1},
      {"wmemset", 3, {VT::PointerSized, VT::I32, VT::PointerSized},
       VT::PointerSized, 1},
      {"wcswidth", 2, {VT::PointerSized, VT::PointerSized}, VT::I32, 1},
      {"mblen", 2, {VT::PointerSized, VT::PointerSized}, VT::I32, 1},
      {"mbstowcs",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::PointerSized,
       1},
      {"wcstombs",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::PointerSized,
       1},
      // <math.h>
      {"ldexp", 1, {VT::Double, VT::I32}, VT::Double, 1},
      {"ldexpf", 1, {VT::Float, VT::I32}, VT::Float, 1},
      {"scalbn", 1, {VT::Double, VT::I32}, VT::Double, 1},
      {"scalbnf", 1, {VT::Float, VT::I32}, VT::Float, 1},
      {"frexp", 1, {VT::Double, VT::PointerSized}, VT::Double, 1},
      {"frexpf", 1, {VT::Float, VT::PointerSized}, VT::Float, 1},
      {"modf", 1, {VT::Double, VT::PointerSized}, VT::Double, 1},
      {"modff", 1, {VT::Float, VT::PointerSized}, VT::Float, 1},
      {"fma", 0, {VT::Double, VT::Double, VT::Double}, VT::Double, 1},
      {"fmaf", 0, {VT::Float, VT::Float, VT::Float}, VT::Float, 1},
      {"sincos",
       2,
       {VT::Double, VT::PointerSized, VT::PointerSized},
       std::nullopt,
       0},
      {"sincosf",
       2,
       {VT::Float, VT::PointerSized, VT::PointerSized},
       std::nullopt,
       0},
      // <string.h> / <stdio.h> / POSIX / Itanium C++ ABI
      {"strncat",
       3,
       {VT::PointerSized, VT::PointerSized, VT::PointerSized},
       VT::PointerSized,
       1},
      {"strpbrk", 2, {VT::PointerSized, VT::PointerSized},
       VT::PointerSized, 1},
      {"strspn", 2, {VT::PointerSized, VT::PointerSized},
       VT::PointerSized, 1},
      {"memrchr", 3, {VT::PointerSized, VT::I8, VT::PointerSized},
       VT::PointerSized, 1},
      {"ungetc", 2, {VT::I32, VT::PointerSized}, VT::I32, 1},
      {"fseeko",
       3,
       {VT::PointerSized, VT::PointerSized, VT::I32},
       VT::I32,
       1},
      {"fseeko64", 3, {}, std::nullopt, 1},
      {"ftello", 1, {VT::PointerSized}, VT::PointerSized, 1},
      {"ftello64", 1, {}, std::nullopt, 1},
      {"sigaltstack", 2, {VT::PointerSized, VT::PointerSized}, VT::I32, 1},
      {"strsignal", 1, {VT::I32}, VT::PointerSized, 1},
      {"tcgetpgrp", 1, {VT::I32}, VT::I32, 1},
      {"if_freenameindex", 1, {VT::PointerSized}, std::nullopt, 0},
      {"__cxa_guard_acquire", 1, {VT::PointerSized}, VT::I32, 1},
      {"__cxa_guard_release", 1, {VT::PointerSized}, std::nullopt, 0},
      {"__cxa_guard_abort", 1, {VT::PointerSized}, std::nullopt, 0},
  };
  bool ok = true;
  for (const ExpectedPrototype &entry : expected) {
    const notdec::bin2llvm::NativeExternalPrototype *prototype =
        lookup(entry.Name);
    std::string prefix = std::string("builtin ") + entry.Name + ": ";
    ok &= expect(prototype != nullptr, (prefix + "missing").c_str());
    if (prototype == nullptr) {
      continue;
    }
    ok &= expect(!prototype->VarArg && !prototype->NoReturn,
                 (prefix + "should be fixed non-noreturn").c_str());
    ok &= expect(prototype->FixedArgs == entry.FixedArgs &&
                     prototype->TypedParams == entry.Params &&
                     prototype->TypedReturn == entry.Return &&
                     prototype->MaxReturnRegisters ==
                         entry.MaxReturnRegisters,
                 (prefix + "signature mismatch").c_str());
    ok &= expect(prototype->ReturnSlots.empty() &&
                     prototype->ParamSlots.empty(),
                 (prefix + "unexpected explicit register slots").c_str());
  }
  return ok;
}

bool testBuiltinC99LibmAndWctypeSlotRewriting() {
  using VT = PrototypeValueType;
  struct SlotCase {
    const char *Name;
    std::vector<VT> Params;
    std::optional<VT> Return;
  };
  const SlotCase cases[] = {
      {"towlower", {VT::I32}, VT::I32},
      {"iswupper", {VT::I32}, VT::I32},
      {"wcslen", {VT::PointerSized}, VT::PointerSized},
      {"ldexp", {VT::Double, VT::I32}, VT::Double},
      {"frexp", {VT::Double, VT::PointerSized}, VT::Double},
      {"modf", {VT::Double, VT::PointerSized}, VT::Double},
      {"fma", {VT::Double, VT::Double, VT::Double}, VT::Double},
      {"sincos",
       {VT::Double, VT::PointerSized, VT::PointerSized},
       std::nullopt},
      {"__cxa_guard_acquire", {VT::PointerSized}, VT::I32},
  };
  bool ok = true;
  for (const SlotCase &slotCase : cases) {
    ok &= runPrototypeSlotRewriteCase(slotCase.Name, slotCase.Params,
                                      slotCase.Return);
  }
  return ok;
}

bool testPoisonAggregateBaseGetsFilledFields() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-poison-aggregate-base", context);
  attachTestAbi(module);

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::StructType *pair = llvm::StructType::get(context, {i64, i64});
  auto *type = llvm::FunctionType::get(pair, {i64}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "poison_aggregate_helper",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *base = llvm::PoisonValue::get(pair);
  llvm::Value *built = builder.CreateInsertValue(base, function->getArg(0), 0);
  builder.CreateRet(built);

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  bool foundAttributedField = false;
  std::set<unsigned> writtenIndices;
  llvm::Value *returned = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
      returned = ret->getReturnValue();
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (llvm::MDNode *source = call->getMetadata("notdec.unknown.source")) {
      for (const llvm::MDOperand &operand : source->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
        if (text != nullptr &&
            text->getString() == "reason=poison_aggregate_field") {
          foundAttributedField = true;
        }
      }
    }
  }
  // 返回的聚合必须是完整写满的 insertvalue 链（基座可以是 poison，但每个字段
  // 都已被覆盖）。
  for (llvm::Value *value = returned; value != nullptr;) {
    auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(value);
    if (insert == nullptr || insert->getNumIndices() != 1) {
      break;
    }
    writtenIndices.insert(insert->getIndices()[0]);
    value = insert->getAggregateOperand();
    if (llvm::isa<llvm::PoisonValue>(value)) {
      break;
    }
  }
  bool allFieldsWritten = writtenIndices.count(0) != 0 &&
                          writtenIndices.count(1) != 0;
  if (!foundAttributedField || !allFieldsWritten) {
    module.print(llvm::errs(), nullptr);
  }
  return expect(cleanup.PoisonAggregateBasesReplaced >= 1,
                "poison aggregate base was not counted") &&
         expect(foundAttributedField,
                "unset aggregate field was not filled with an attributed "
                "unknown") &&
         expect(allFieldsWritten,
                "returned aggregate still has an unwritten (poison) field") &&
         verifyOk(module,
                  "module failed verifier after poison aggregate base test");
}

bool testFinalCleanupReplacesPoisonReturnValue() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-poison-return", context);
  attachTestAbi(module);

  auto *type = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "poison_return", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateRet(llvm::PoisonValue::get(llvm::Type::getInt32Ty(context)));

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);
  auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&function->getEntryBlock().back());
  auto *unknown = ret == nullptr
                      ? nullptr
                      : llvm::dyn_cast_or_null<llvm::CallInst>(
                            ret->getReturnValue());
  bool hasSource = false;
  if (unknown != nullptr) {
    if (llvm::Function *callee = unknown->getCalledFunction()) {
      hasSource = callee->getName() == "notdec.unknown.i32";
    }
    hasSource = hasSource &&
                unknown->getMetadata("notdec.unknown.source") != nullptr;
  }
  if (!hasSource) {
    module.print(llvm::errs(), nullptr);
  }

  return expect(cleanup.PoisonReturnValuesReplaced >= 1,
                "poison return value was not counted") &&
         expect(unknown != nullptr,
                "poison return value was not replaced with a call") &&
         expect(hasSource,
                "poison return value has no attributed unknown helper") &&
         verifyOk(module, "module failed verifier after poison return test");
}

bool testFinalCleanupFillsOnlyUncoveredPoisonAggregateFields() {
  llvm::LLVMContext context;
  llvm::Module module("final-cleanup-poison-aggregate-chain", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  // 用 load 出来的非常量，避免 IRBuilder 把 insertvalue 折成 ConstantStruct。
  auto *source = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "poison_aggregate_source");
  auto countUnknownCalls = [](const llvm::Function &function) {
    unsigned count = 0;
    for (const llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr || call->getCalledFunction() == nullptr) {
        continue;
      }
      if (call->getCalledFunction()->getName().starts_with(
              "notdec.unknown.")) {
        ++count;
      }
    }
    return count;
  };

  // 整条链覆盖两个字段：poison 基座不会被观察到，不该补 unknown。
  auto *fullType = llvm::StructType::get(context, {i64Type, i64Type});
  llvm::Function *full = llvm::Function::Create(
      llvm::FunctionType::get(fullType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "poison_aggregate_full", module);
  {
    llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", full);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *value = builder.CreateLoad(i64Type, source, "value");
    llvm::Value *first = builder.CreateInsertValue(
        llvm::PoisonValue::get(fullType), value, {0});
    llvm::Value *second = builder.CreateInsertValue(
        first, builder.CreateAdd(value, llvm::ConstantInt::get(i64Type, 1)),
        {1});
    builder.CreateRet(second);
  }

  // 只覆盖中间字段：另外两个字段要补 unknown。
  auto *partialType =
      llvm::StructType::get(context, {i64Type, i64Type, i64Type});
  llvm::Function *partial = llvm::Function::Create(
      llvm::FunctionType::get(partialType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "poison_aggregate_partial", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", partial);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *value = builder.CreateLoad(i64Type, source, "value");
    llvm::Value *only = builder.CreateInsertValue(
        llvm::PoisonValue::get(partialType), value, {1});
    builder.CreateRet(only);
  }

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);
  bool fullHasPoison = false;
  for (llvm::Instruction &inst : llvm::instructions(*full)) {
    for (llvm::Value *operand : inst.operands()) {
      if (llvm::isa<llvm::PoisonValue>(operand)) {
        fullHasPoison = true;
      }
    }
  }
  return expect(cleanup.PoisonAggregateBasesReplaced == 2,
                "final cleanup did not visit both poison aggregate bases") &&
         expect(countUnknownCalls(*full) == 0,
                "fully covered poison aggregate chain created dead unknowns") &&
         expect(!fullHasPoison,
                "fully covered poison aggregate chain kept a poison base") &&
         expect(countUnknownCalls(*partial) == 2,
                "partially covered poison aggregate did not fill both fields") &&
         verifyOk(module,
                  "module failed verifier after poison aggregate chain test");
}

bool testFinalCleanupReplacesPoisonBranchCondition() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-poison-condition", context);
  attachTestAbi(module);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "poison_condition", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *taken = llvm::BasicBlock::Create(context, "taken", function);
  llvm::BasicBlock *other = llvm::BasicBlock::Create(context, "other", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(llvm::PoisonValue::get(llvm::Type::getInt1Ty(context)),
                       taken, other);
  builder.SetInsertPoint(taken);
  builder.CreateRetVoid();
  builder.SetInsertPoint(other);
  builder.CreateRetVoid();

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);
  auto *branch =
      llvm::dyn_cast<llvm::BranchInst>(&function->getEntryBlock().back());
  llvm::Value *condition =
      branch != nullptr && branch->isConditional() ? branch->getCondition()
                                                   : nullptr;
  auto *unknown = llvm::dyn_cast_or_null<llvm::CallInst>(condition);
  bool hasSource = false;
  if (unknown != nullptr) {
    if (llvm::Function *callee = unknown->getCalledFunction()) {
      hasSource = callee->getName().starts_with("notdec.unknown.");
    }
    hasSource = hasSource &&
                unknown->getMetadata("notdec.unknown.source") != nullptr;
  }
  if (!hasSource) {
    module.print(llvm::errs(), nullptr);
  }

  return expect(cleanup.PoisonControlFlowConditionsReplaced >= 1,
                "poison branch condition was not counted") &&
         expect(unknown != nullptr,
                "poison branch condition was not replaced with a call") &&
         expect(hasSource,
                "poison branch condition has no attributed unknown helper") &&
         verifyOk(module, "module failed verifier after poison condition test");
}

bool testFinalCleanupKeepsMetadataWhenRegisterAccessRemains() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-residue", context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_residue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *live = loadRegister(builder, rbx, "RBX", "rbx.live");
  // 用全局作为 sink：本地不逃逸 alloca 会被 DSE 掉，读也随之变死，测不到
  // “仍有活寄存器访问”的场景。
  auto *sink = new llvm::GlobalVariable(
      module, rbx->getValueType(), false, llvm::GlobalValue::InternalLinkage,
      llvm::Constant::getNullValue(rbx->getValueType()), "residue_sink");
  builder.CreateStore(live, sink);
  builder.CreateRetVoid();

  llvm::LLVMContext &moduleContext = module.getContext();
  llvm::Metadata *field[] = {
      llvm::MDString::get(moduleContext, "loads_replaced=0"),
  };
  function->setMetadata("notdec.register.summary_ssa",
                        llvm::MDNode::get(moduleContext, field));

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  return expect(module.getGlobalVariable("RBX") != nullptr,
                "live RBX global was removed") &&
         expect(function->getMetadata("notdec.register.summary_ssa") != nullptr,
                "metadata was cleared while register access remained") &&
         expect(cleanup.RemainingRegisterAccesses == 1,
                "final cleanup did not report remaining register access") &&
         verifyOk(module, "module failed verifier after residue cleanup test");
}

bool testFinalCleanupCountsPartialWriteResidue() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-partial-write", context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_partial_write", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rbx->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  builder.CreateCall(
      partialWrite,
      {rbx, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 7),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  builder.CreateRetVoid();

  llvm::LLVMContext &moduleContext = module.getContext();
  llvm::Metadata *field[] = {
      llvm::MDString::get(moduleContext, "loads_replaced=0"),
  };
  function->setMetadata("notdec.register.summary_ssa",
                        llvm::MDNode::get(moduleContext, field));

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  return expect(module.getGlobalVariable("RBX") != nullptr,
                "partial write RBX global was removed") &&
         expect(function->getMetadata("notdec.register.summary_ssa") != nullptr,
                "metadata was cleared while partial write remained") &&
         expect(cleanup.RemainingRegisterAccesses == 1,
                "final cleanup did not count partial write residue") &&
         verifyOk(module,
                  "module failed verifier after partial write cleanup test");
}

bool testFinalCleanupCountsPartialReadResidue() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-partial-read", context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_partial_read", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rbx->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Value *value = builder.CreateCall(
      partialRead,
      {rbx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  llvm::Value *sinkPointer = builder.CreateIntToPtr(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 4096),
      llvm::PointerType::get(context, 0), "sink");
  builder.CreateStore(value, sinkPointer);
  builder.CreateRetVoid();

  llvm::LLVMContext &moduleContext = module.getContext();
  llvm::Metadata *field[] = {
      llvm::MDString::get(moduleContext, "loads_replaced=0"),
  };
  function->setMetadata("notdec.register.summary_ssa",
                        llvm::MDNode::get(moduleContext, field));

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  return expect(module.getGlobalVariable("RBX") != nullptr,
                "partial read RBX global was removed") &&
         expect(function->getMetadata("notdec.register.summary_ssa") != nullptr,
                "metadata was cleared while partial read remained") &&
         expect(cleanup.RemainingRegisterAccesses == 1,
                "final cleanup did not count partial read residue") &&
         verifyOk(module,
                  "module failed verifier after partial read cleanup test");
}

bool testFinalCleanupDropsDeadPartialReadsAfterValueRangeLowering() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-dead-value-range", context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_dead_value_range", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rbx->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *insert =
      notdec::bin2llvm::getOrInsertNativeRegisterValueInsert(
          module, llvm::Type::getInt64Ty(context),
          llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Value *low = builder.CreateCall(
      partialRead,
      {rbx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  llvm::Value *high = builder.CreateCall(
      partialRead,
      {rbx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  llvm::Value *full = builder.CreateCall(
      insert, {llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0), low,
               llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  full = builder.CreateCall(
      insert, {full, high,
               llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  (void)full;
  builder.CreateRetVoid();

  llvm::LLVMContext &moduleContext = module.getContext();
  llvm::Metadata *field[] = {
      llvm::MDString::get(moduleContext, "loads_replaced=0"),
  };
  function->setMetadata("notdec.register.summary_ssa",
                        llvm::MDNode::get(moduleContext, field));

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  return expect(cleanup.ValueRangeHelpersLowered == 2,
                "dead value range helpers were not lowered") &&
         expect(cleanup.DeadRegisterReadsRemoved == 2,
                "dead partial reads after value range lowering remained") &&
         expect(module.getGlobalVariable("RBX") == nullptr,
                "dead RBX global remained after value range cleanup") &&
         expect(!functionHasAnyRegisterSummaryMetadata(*function),
                "metadata remained after dead value range cleanup") &&
         expect(cleanup.RemainingRegisterAccesses == 0,
                "dead value range cleanup left register residue") &&
         verifyOk(module,
                  "module failed verifier after dead value range cleanup test");
}

bool testUnsignedAddCorrectionMagicFold() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-unsigned-add-correction", context);
  // clang -O2 x86-64：x/7 → M=0x2492492492492493、shrq $2（前面还有 >>1）。
  //                     x/4095 → M=0x10010010010011、shrq $11。
  const MagicDivisionCase cases[] = {
      {7, 0x2492492492492493ULL, 2},
      {4095, 0x10010010010011ULL, 11},
  };
  for (const MagicDivisionCase &testCase : cases) {
    buildUnsignedAddFormFunction(
        module, "uadd_" + std::to_string(testCase.ExpectedDivisor), testCase,
        64);
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = true;
  for (const MagicDivisionCase &testCase : cases) {
    llvm::Function *function = module.getFunction(
        "uadd_" + std::to_string(testCase.ExpectedDivisor));
    allFolded &=
        expect(function != nullptr, "unsigned add-form function is missing") &&
        expect(functionHasUdivBy(*function, testCase.ExpectedDivisor),
               "unsigned add-form chain was not folded back to udiv") &&
        expect(!functionHasMul(*function),
               "unsigned add-form chain survived the udiv fold");
  }

  return expect(peephole.ConstantDivisionsRecognized == std::size(cases),
                "unexpected number of recognized add-form divisions") &&
         expect(peephole.SignedConstantDivisionsRecognized == 0,
                "add-form fold counted as signed") &&
         allFolded &&
         verifyOk(module, "module failed verifier after add-form fold");
}

bool testSignedNegativeMagicAddXFormFold() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-signed-negative-magic-addx", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i128 = llvm::Type::getInt128Ty(context);
  auto *type = llvm::FunctionType::get(i64, {i64}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "saddx_100", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *wide = builder.CreateSExt(x, i128);
  // 机器里的常量是 64 位 0xA3D70A3D70A3D70B，按有符号解释是负数，lift 成
  // 符号扩展过的 i128 常量。
  llvm::Value *product = builder.CreateNSWMul(
      wide, llvm::ConstantInt::get(
                i128, llvm::APInt(64, 0xA3D70A3D70A3D70BULL).sext(128)));
  llvm::Value *high = builder.CreateLShr(product, llvm::ConstantInt::get(i128, 64));
  llvm::Value *h = builder.CreateTrunc(high, i64, "high_half");
  llvm::Value *sum = builder.CreateAdd(x, h);
  llvm::Value *shifted =
      builder.CreateAShr(sum, llvm::ConstantInt::get(i64, 6));
  llvm::Value *sign = builder.CreateLShr(sum, llvm::ConstantInt::get(i64, 63));
  builder.CreateRet(builder.CreateAdd(shifted, sign, "quotient"));

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  return expect(peephole.SignedConstantDivisionsRecognized == 1,
                "negative-magic add-x form was not recognized") &&
         expect(functionHasSdivBy(*function, 100),
                "negative-magic add-x form did not fold to sdiv 100") &&
         expect(!functionHasMul(*function),
                "negative-magic add-x form survived the sdiv fold") &&
         verifyOk(module, "module failed verifier after add-x fold");
}

bool testSignedDivisionSubFormFold() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-signed-sub-form", context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  // (d, M, sarq 移位量) 取自 fortune 的实际机器码。
  const uint64_t divisor = 26;
  const uint64_t magic = 1321528399ULL;
  const unsigned shift = 35;
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(i32, {i32}, false),
      llvm::GlobalValue::ExternalLinkage, "sub_form_sdiv_26", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *wrapped = wrapRegisterWidthRoundTrip(builder, x, 32);
  llvm::Value *wide = builder.CreateSExt(wrapped, i64);
  llvm::Value *product = builder.CreateNSWMul(
      wide, llvm::ConstantInt::get(i64, magic));
  llvm::Value *shifted = builder.CreateTrunc(
      builder.CreateAShr(product, llvm::ConstantInt::get(i64, shift)), i32);
  llvm::Value *sign = builder.CreateAShr(
      wrapped, llvm::ConstantInt::get(i32, 31));
  llvm::Value *quotient = builder.CreateSub(
      shifted, wrapRegisterWidthRoundTrip(builder, sign, 32), "quotient");
  builder.CreateRet(builder.CreateSub(
      x, builder.CreateMul(quotient, llvm::ConstantInt::get(i32, divisor)),
      "remainder"));

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool hasI64Mul = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (inst.getOpcode() == llvm::Instruction::Mul &&
        inst.getType()->isIntegerTy(64)) {
      hasI64Mul = true;
    }
  }
  return expect(peephole.SignedConstantDivisionsRecognized == 1,
                "sub-form signed quotient was not recognized") &&
         expect(functionHasSdivBy(*function, divisor),
                "sub-form signed quotient did not fold to sdiv 26") &&
         expect(!hasI64Mul,
                "sub-form magic multiply survived the sdiv fold") &&
         verifyOk(module, "module failed verifier after sub-form fold");
}

bool testX86_64Signed32BitAshrBeforeTruncFold() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-signed-32-ashr-before-trunc", context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  struct Case {
    uint64_t Divisor;
    uint64_t Magic;
    unsigned AshrShift;
  };
  // (d, M, sarq 移位量) 取自 clang -m64 -O2 的真实输出。
  const Case cases[] = {
      {3, 0x55555556ULL, 32},    {9, 0x38E38E39ULL, 33},
      {11, 0x2E8BA2E9ULL, 33},   {13, 0x4EC4EC4FULL, 34},
      {1000, 0x10624DD3ULL, 38}, {1000000000, 0x44B82FA1ULL, 60},
  };
  for (const Case &testCase : cases) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(i32, {i32}, false),
        llvm::GlobalValue::ExternalLinkage,
        "x64_s32_ashr_" + std::to_string(testCase.Divisor), module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *wide = builder.CreateSExt(function->getArg(0), i64);
    llvm::Value *product = builder.CreateNSWMul(
        wide, llvm::ConstantInt::get(i64, testCase.Magic));
    llvm::Value *shifted = builder.CreateAShr(
        product, llvm::ConstantInt::get(i64, testCase.AshrShift));
    llvm::Value *quotient = builder.CreateTrunc(shifted, i32);
    llvm::Value *sign = builder.CreateTrunc(
        builder.CreateLShr(product, llvm::ConstantInt::get(i64, 63)), i32);
    builder.CreateRet(builder.CreateAdd(quotient, sign));
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = true;
  for (const Case &testCase : cases) {
    llvm::Function *function = module.getFunction(
        "x64_s32_ashr_" + std::to_string(testCase.Divisor));
    allFolded &=
        expect(function != nullptr, "x64 i32 ashr-form function is missing") &&
        expect(functionHasSdivBy(*function, testCase.Divisor),
               "x64 i32 ashr-form chain was not folded back to sdiv") &&
        expect(!functionHasMul(*function),
               "x64 i32 ashr-form chain survived the sdiv fold");
  }

  return expect(peephole.SignedConstantDivisionsRecognized == std::size(cases),
                "unexpected number of recognized x64 i32 ashr divisions") &&
         expect(peephole.ConstantDivisionsRecognized == 0,
                "x64 i32 ashr fold counted as unsigned") &&
         allFolded &&
         verifyOk(module, "module failed verifier after x64 i32 ashr fold");
}

bool testX86_64Signed32BitNegativeMagicAddXWithRoundTrips() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-signed-32-addx-round-trips", context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  struct Case {
    uint64_t Divisor;
    uint64_t Magic32;
    unsigned PostShift;
  };
  // (d, 32 位负魔数的低 W 位, ashr 移位量) 取自 clang -m64 -O2 的真实输出。
  const Case cases[] = {
      {7, 0x92492493ULL, 2},
      {60, 0x88888889ULL, 5},
      {65535, 0x80008001ULL, 15},
  };
  for (const Case &testCase : cases) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(i32, {i32}, false),
        llvm::GlobalValue::ExternalLinkage,
        "x64_s32_addx_" + std::to_string(testCase.Divisor), module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *x = function->getArg(0);
    llvm::Value *wide = builder.CreateSExt(x, i64);
    llvm::Value *product = builder.CreateNSWMul(
        wide, llvm::ConstantInt::get(
                  i64, llvm::APInt(32, testCase.Magic32).sext(64)));
    llvm::Value *high = builder.CreateTrunc(
        builder.CreateLShr(product, llvm::ConstantInt::get(i64, 32)), i32);
    llvm::Value *wrappedX = builder.CreateTrunc(wide, i32);
    llvm::Value *sum = builder.CreateAdd(wrappedX, high);
    llvm::Value *wrappedSum = wrapRegisterWidthRoundTrip(builder, sum, 32);
    llvm::Value *shifted = builder.CreateAShr(
        wrappedSum, llvm::ConstantInt::get(i32, testCase.PostShift));
    llvm::Value *sign = builder.CreateLShr(
        wrappedSum, llvm::ConstantInt::get(i32, 31));
    builder.CreateRet(builder.CreateAdd(
        wrapRegisterWidthRoundTrip(builder, shifted, 32),
        wrapRegisterWidthRoundTrip(builder, sign, 32), "quotient"));
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = true;
  for (const Case &testCase : cases) {
    llvm::Function *function = module.getFunction(
        "x64_s32_addx_" + std::to_string(testCase.Divisor));
    allFolded &=
        expect(function != nullptr, "x64 i32 add-x function is missing") &&
        expect(functionHasSdivBy(*function, testCase.Divisor),
               "x64 i32 add-x chain was not folded back to sdiv") &&
        expect(!functionHasMul(*function),
               "x64 i32 add-x chain survived the sdiv fold");
  }

  return expect(peephole.SignedConstantDivisionsRecognized == std::size(cases),
                "unexpected number of recognized x64 i32 add-x divisions") &&
         allFolded &&
         verifyOk(module, "module failed verifier after x64 i32 add-x fold");
}

bool testUnsigned32BitAddCorrectionWithRoundTrips() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-unsigned-32-add-round-trips", context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  struct Case {
    uint64_t Divisor;
    uint64_t Magic;
    unsigned PostShift;
  };
  // (d, M, 最后的 shrl 移位量) 取自 clang -m64 -O2 对 uint32_t x/7、x/4095 的输出。
  const Case cases[] = {
      {7, 613566757ULL, 2},
      {4095, 1048833ULL, 11},
  };
  for (const Case &testCase : cases) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(i32, {i32}, false),
        llvm::GlobalValue::ExternalLinkage,
        "x64_u32_add_" + std::to_string(testCase.Divisor), module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *x = function->getArg(0);
    llvm::Value *wide = builder.CreateZExt(x, i64);
    llvm::Value *product = builder.CreateNUWMul(
        wide, llvm::ConstantInt::get(i64, testCase.Magic));
    llvm::Value *high = builder.CreateTrunc(
        builder.CreateLShr(product, llvm::ConstantInt::get(i64, 32)), i32);
    llvm::Value *difference = builder.CreateSub(x, high);
    llvm::Value *halved = builder.CreateLShr(
        wrapRegisterWidthRoundTrip(builder, difference, 32),
        llvm::ConstantInt::get(i32, 1));
    llvm::Value *sum = builder.CreateAdd(
        high, wrapRegisterWidthRoundTrip(builder, halved, 32));
    builder.CreateRet(builder.CreateLShr(
        wrapRegisterWidthRoundTrip(builder, sum, 32),
        llvm::ConstantInt::get(i32, testCase.PostShift), "quotient"));
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = true;
  for (const Case &testCase : cases) {
    llvm::Function *function = module.getFunction(
        "x64_u32_add_" + std::to_string(testCase.Divisor));
    allFolded &=
        expect(function != nullptr, "x64 u32 add-form function is missing") &&
        expect(functionHasUdivBy(*function, testCase.Divisor),
               "x64 u32 add-form chain was not folded back to udiv") &&
        expect(!functionHasMul(*function),
               "x64 u32 add-form chain survived the udiv fold");
  }

  return expect(peephole.ConstantDivisionsRecognized == std::size(cases),
                "unexpected number of recognized x64 u32 add-form divisions") &&
         expect(peephole.SignedConstantDivisionsRecognized == 0,
                "x64 u32 add-form fold counted as signed") &&
         allFolded &&
         verifyOk(module, "module failed verifier after x64 u32 add-form fold");
}

bool testWrappedRoundTripUnknownMagicIsLeftAlone() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-wrapped-unknown-magic", context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(i32, {i32}, false),
      llvm::GlobalValue::ExternalLinkage, "wrapped_junk", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *wide = builder.CreateSExt(x, i64);
  llvm::Value *product = builder.CreateNSWMul(
      wide, llvm::ConstantInt::get(
                i64, llvm::APInt(32, 0x12345678ULL).sext(64)));
  llvm::Value *high = builder.CreateTrunc(
      builder.CreateLShr(product, llvm::ConstantInt::get(i64, 32)), i32);
  llvm::Value *sum =
      builder.CreateAdd(builder.CreateTrunc(wide, i32), high);
  llvm::Value *wrappedSum = wrapRegisterWidthRoundTrip(builder, sum, 32);
  llvm::Value *shifted = builder.CreateAShr(
      wrappedSum, llvm::ConstantInt::get(i32, 2));
  llvm::Value *sign = builder.CreateLShr(
      wrappedSum, llvm::ConstantInt::get(i32, 31));
  builder.CreateRet(builder.CreateAdd(
      wrapRegisterWidthRoundTrip(builder, shifted, 32),
      wrapRegisterWidthRoundTrip(builder, sign, 32), "quotient"));

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool sawSdiv = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    sawSdiv |= inst.getOpcode() == llvm::Instruction::SDiv;
  }

  return expect(peephole.SignedConstantDivisionsRecognized == 0,
                "wrapped non-division magic must not be recognized") &&
         expect(functionHasMul(*function),
                "wrapped non-division magic lost its multiply") &&
         expect(!sawSdiv, "wrapped non-division magic was folded to an sdiv") &&
         verifyOk(module, "module failed verifier after wrapped junk skip");
}

bool testFinalCleanupRunsGlobalDCEForUnusedIntrinsicDeclarations() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-globaldce", context);

  llvm::Intrinsic::getOrInsertDeclaration(&module,
                                          llvm::Intrinsic::ssub_with_overflow,
                                          {llvm::Type::getInt8Ty(context)});
  auto *helperType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function::Create(helperType, llvm::GlobalValue::ExternalLinkage,
                         "notdec.register.summary_return.i64", module);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_globaldce", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  return expect(!moduleHasOverflowIntrinsicDeclaration(module),
                "unused overflow intrinsic declaration remained") &&
         expect(!moduleHasFunctionNamed(module,
                                        "notdec.register.summary_return.i64"),
                "unused register summary helper declaration remained") &&
         verifyOk(module,
                  "module failed verifier after globaldce cleanup test");
}

bool testFinalCleanupDropsDeadUnknownValueCalls() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-dead-unknown", context);

  auto *unknownType =
      llvm::FunctionType::get(llvm::Type::getInt32Ty(context), {}, false);
  llvm::Function *unknown =
      llvm::Function::Create(unknownType, llvm::GlobalValue::ExternalLinkage,
                             "notdec.unknown.i32", module);
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_dead_unknown", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(unknown, {}, "dead_unknown");
  llvm::CallInst *live = builder.CreateCall(unknown, {}, "live_unknown");
  builder.CreateStore(live, sink);
  builder.CreateRetVoid();

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  unsigned unknownCalls = 0;
  bool storeUsesUnknown = false;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (isUnknownValueCall(&inst)) {
      ++unknownCalls;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    storeUsesUnknown |= store != nullptr &&
                        store->getPointerOperand() == sink &&
                        isUnknownValueCall(store->getValueOperand());
  }

  return expect(unknownCalls == 1,
                "final cleanup kept wrong number of unknown value calls") &&
         expect(storeUsesUnknown, "live unknown value call was removed") &&
         expect(cleanup.DeadUnknownValuesRemoved == 1,
                "final cleanup did not count dead unknown value") &&
         expect(moduleHasUsedFunctionNamed(module, "notdec.unknown.i32"),
                "live unknown helper declaration was removed") &&
         verifyOk(module,
                  "module failed verifier after dead unknown cleanup test");
}

bool testFinalCleanupDropsUnusedUserOpPlaceholders() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-userop", context);

  auto *type = llvm::FunctionType::get(
      llvm::Type::getInt64Ty(context),
      {llvm::Type::getInt64Ty(context), llvm::Type::getInt8Ty(context)}, false);
  llvm::Function *used = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage,
      "notdec.register.userop.crc32.i64.i64.i8", module);
  llvm::Function *unused = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context),
                              {llvm::Type::getInt32Ty(context)}, false),
      llvm::GlobalValue::ExternalLinkage,
      "notdec.register.userop.cpuid.i64.i32", module);

  auto *callerType = llvm::FunctionType::get(llvm::Type::getInt64Ty(context),
                                             {llvm::Type::getInt64Ty(context)},
                                             false);
  llvm::Function *function = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "userop_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateRet(builder.CreateCall(
      used, {function->getArg(0),
             llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0x56)},
      "crc"));

  // 关掉 GlobalDCE，确保是 helper 声明清理在做这件事（真实 pipeline 里
  // GlobalDCE 可能先把没人用的声明一起带走）。
  notdec::bin2llvm::NativeRegisterFinalCleanupOptions options;
  options.RunGlobalDCE = false;
  auto cleanup =
      notdec::bin2llvm::runNativeRegisterFinalCleanup(module, options);

  return expect(module.getFunction("notdec.register.userop.crc32.i64.i64.i8") !=
                    nullptr,
                "used userop placeholder was removed") &&
         expect(module.getFunction("notdec.register.userop.cpuid.i64.i32") ==
                    nullptr,
                "unused userop placeholder declaration was kept") &&
         expect(cleanup.HelperDeclarationsRemoved == 1,
                "unused userop declaration removal was not counted") &&
         verifyOk(module,
                  "module failed verifier after userop declaration cleanup");
}

bool testFinalCleanupLowersValueRangeHelpers() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-final-cleanup-value-range", context);

  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *type = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt64Ty(context)}, false);
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_value_range", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Argument *arg = function->getArg(0);
  llvm::Function *extract =
      notdec::bin2llvm::getOrInsertNativeRegisterValueExtract(
          module, llvm::Type::getInt64Ty(context),
          llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *insert =
      notdec::bin2llvm::getOrInsertNativeRegisterValueInsert(
          module, llvm::Type::getInt64Ty(context),
          llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Value *low = builder.CreateCall(
      extract,
      {arg, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  llvm::Value *full = builder.CreateCall(
      insert,
      {arg, low, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  builder.CreateStore(full, sink);
  builder.CreateRetVoid();

  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  bool hasValueRangeCall = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    hasValueRangeCall |= call != nullptr &&
                         call->getCalledFunction() != nullptr &&
                         notdec::bin2llvm::isNativeRegisterValueRangeName(
                             call->getCalledFunction()->getName());
  }

  return expect(cleanup.ValueRangeHelpersLowered == 2,
                "value range helpers were not lowered") &&
         expect(!hasValueRangeCall, "value range helper call remained") &&
         expect(!moduleHasFunctionNamed(module, "notdec.reg.extract.i64.i32"),
                "value range extract declaration remained") &&
         expect(!moduleHasFunctionNamed(module, "notdec.reg.insert.i64.i32"),
                "value range insert declaration remained") &&
         verifyOk(module,
                  "module failed verifier after value range helper cleanup");
}

bool testEraseDeadUnknownValueCalls() {
  llvm::LLVMContext context;
  llvm::Module module("final-cleanup-dead-unknown", context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "dead_unknown_sweep", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::FunctionCallee unknown = module.getOrInsertFunction(
      "notdec.unknown.i64", llvm::FunctionType::get(i64Type, {}, false));
  builder.CreateCall(unknown);
  llvm::Value *live = builder.CreateCall(unknown);
  builder.CreateStore(live, sink);
  builder.CreateRetVoid();

  uint64_t removed = notdec::bin2llvm::eraseDeadUnknownValueCalls(module);
  unsigned remaining = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == "notdec.unknown.i64") {
      ++remaining;
    }
  }

  return expect(removed == 1, "unused unknown call was not removed") &&
         expect(remaining == 1, "used unknown call was removed") &&
         verifyOk(module, "module failed verifier after dead unknown sweep");
}

// mixed 调用边界场景：外部链接的 ABI callee，true 路径把 RDI 写成常量、
// false 路径不动 RDI ⇒ RDI 的出口 provenance 是 Mixed；caller 在 merge 块
// 再读 RDI（那里没有本地定义，值只能来自调用边界）。

// ABI 未定义位的记账口径：带 !notdec.abi_undefined 的值不能算进"建模缺口"，
// 否则修 ABI 事实会被当成修 bug，指标会朝错的方向优化。
bool testAbiUndefinedValuesAreAuditedSeparately() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-abi-undefined-audit", context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "sink");
  llvm::FunctionCallee unknown = module.getOrInsertFunction(
      "notdec.unknown.i64", llvm::FunctionType::get(i64Type, {}, false));

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "audited_unknowns", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  auto *gap = builder.CreateCall(unknown, {}, "gap");
  gap->setMetadata(
      "notdec.unknown.source",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(
                             context, "reason=callee_summary_missing"),
                         llvm::MDString::get(context, "function=audited_unknowns"),
                         llvm::MDString::get(context, "callee=some_callee")}));
  auto *abiUndefined = builder.CreateCall(unknown, {}, "abi.undefined");
  abiUndefined->setMetadata(
      "notdec.unknown.source",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context,
                                             "reason=abi_undefined_bits"),
                         llvm::MDString::get(context,
                                             "function=audited_unknowns"),
                         llvm::MDString::get(context, "callee=double_callee"),
                         llvm::MDString::get(context, "register=ZMM0"),
                         llvm::MDString::get(context, "kind=abi_undefined")}));
  abiUndefined->setMetadata(
      "notdec.abi_undefined",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "register=ZMM0"),
                         llvm::MDString::get(context, "callee=double_callee")}));
  builder.CreateStore(gap, sink);
  builder.CreateStore(abiUndefined, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterValueSourceAudit audit =
      notdec::bin2llvm::auditNativeRegisterValueSources(module);
  std::map<std::string, uint64_t> remaining =
      notdec::bin2llvm::countRemainingUnknownValues(module);

  uint64_t countedUnknowns = 0;
  for (const auto &[reason, count] : audit.UnknownValuesByReason) {
    (void)reason;
    countedUnknowns += count;
  }
  uint64_t countedRemaining = 0;
  for (const auto &[key, count] : remaining) {
    (void)key;
    countedRemaining += count;
  }

  return expect(audit.AbiUndefinedValues == 1,
                "audit did not isolate the abi undefined value") &&
         expect(audit.AbiUndefinedByCallee.count("double_callee") == 1,
                "audit lost the abi undefined callee attribution") &&
         expect(countedUnknowns == 1,
                "audit counted the abi undefined value as a model unknown") &&
         expect(audit.UnknownValuesByReason.count("callee_summary_missing") == 1,
                "audit lost the real unknown reason") &&
         expect(remaining.count("callee_summary_missing:some_callee") == 1,
                "remaining unknown tally lost the real unknown") &&
         expect(countedRemaining == 1,
                "remaining unknown tally still counts abi undefined values") &&
         verifyOk(module, "module failed verifier after abi undefined audit test");
}

// Phase 0 回归（logs/20261201-01-local-ssa-deferred-interface-plan.md §1.2
// Case 3）：x86-64 低 32 位 GPR 写在提升层是两条写
//
//   notdec.partial_write.i64.i32(@RAX, %low, 0)   ; 写 EAX，[8:32) 也必须是新值
//   notdec.partial_write.i64.i32(@RAX, 0, 32)     ; 显式清 [32:64)
//
// 也就是说 [0:32) 里没有被读到的高位仍然是"写出的 0"，不是旧值。按声明宽度
// 窄化（B 模式）会把这条写改窄成 .i8，[8:32) 于是退回旧值；该模式默认关闭，所以
// 必须看不到这种声明宽度改写，且调用者对 RAX 的 64 位读必须由零扩展的返回值承载。

// Coalesced group creation/naming must follow function block order, not
// pointer-keyed block map order.
bool testPhiCoalescingOrdersGroupsByBlockOrder() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-phi-coalesce-order", context);
  attachTestAbi(module);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *sink = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "phi_order_sink");

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i1Type, i1Type, i64Type, i64Type},
                              false),
      llvm::GlobalValue::ExternalLinkage, "phi_coalesce_order", module);
  // Create A blocks before B blocks so pointer order is A < B.
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *leftA =
      llvm::BasicBlock::Create(context, "leftA", function);
  llvm::BasicBlock *rightA =
      llvm::BasicBlock::Create(context, "rightA", function);
  llvm::BasicBlock *mergeA =
      llvm::BasicBlock::Create(context, "mergeA", function);
  llvm::BasicBlock *leftB =
      llvm::BasicBlock::Create(context, "leftB", function);
  llvm::BasicBlock *rightB =
      llvm::BasicBlock::Create(context, "rightB", function);
  llvm::BasicBlock *mergeB =
      llvm::BasicBlock::Create(context, "mergeB", function);

  auto makePhiMetadata = [&](const char *name, uint64_t offset) {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, std::string("name=") + name),
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i64Type, offset))};
    return llvm::MDNode::get(context, fields);
  };
  auto emitSplit = [&](llvm::BasicBlock *block, llvm::BasicBlock *target,
                       llvm::Value *source, const char *prefix) {
    llvm::IRBuilder<> builder(block);
    llvm::Value *lo = builder.CreateTrunc(
        source, i8Type, (std::string(prefix) + ".lo").c_str());
    llvm::Value *shifted = builder.CreateLShr(
        source, llvm::ConstantInt::get(i16Type, 8),
        (std::string(prefix) + ".shr").c_str());
    llvm::Value *hi = builder.CreateTrunc(
        shifted, i8Type, (std::string(prefix) + ".hi").c_str());
    builder.CreateBr(target);
    return std::pair<llvm::Value *, llvm::Value *>(lo, hi);
  };
  auto emitMerge = [&](llvm::BasicBlock *merge, llvm::BasicBlock *left,
                       llvm::BasicBlock *right,
                       std::pair<llvm::Value *, llvm::Value *> leftValues,
                       std::pair<llvm::Value *, llvm::Value *> rightValues,
                       const char *prefix) {
    llvm::IRBuilder<> builder(merge);
    llvm::PHINode *p0 = builder.CreatePHI(
        i8Type, 2, (std::string(prefix) + ".range_summary_ssa").c_str());
    llvm::PHINode *p1 = builder.CreatePHI(
        i8Type, 2, (std::string(prefix) + ".range_summary_ssa.1").c_str());
    p0->addIncoming(leftValues.first, left);
    p0->addIncoming(rightValues.first, right);
    p1->addIncoming(leftValues.second, left);
    p1->addIncoming(rightValues.second, right);
    p0->setMetadata("notdec.register.summary_ssa.phi",
                    makePhiMetadata("RAX", 0));
    p1->setMetadata("notdec.register.summary_ssa.phi",
                    makePhiMetadata("RAX", 8));
    llvm::Value *combined =
        builder.CreateAdd(p0, p1, (std::string(prefix) + ".sum").c_str());
    builder.CreateStore(combined, sink);
  };

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *sourceA = entryBuilder.CreateTrunc(
      function->getArg(2), i16Type, "source.a");
  llvm::Value *sourceB = entryBuilder.CreateTrunc(
      function->getArg(3), i16Type, "source.b");
  entryBuilder.CreateCondBr(function->getArg(0), leftA, rightA);
  auto leftAValues = emitSplit(leftA, mergeA, sourceA, "leftA");
  auto rightAValues = emitSplit(rightA, mergeA, sourceB, "rightA");
  emitMerge(mergeA, leftA, rightA, leftAValues, rightAValues, "RAX");
  llvm::IRBuilder<> mergeABuilder(mergeA);
  mergeABuilder.CreateCondBr(function->getArg(1), leftB, rightB);
  auto leftBValues = emitSplit(leftB, mergeB, sourceA, "leftB");
  auto rightBValues = emitSplit(rightB, mergeB, sourceB, "rightB");
  emitMerge(mergeB, leftB, rightB, leftBValues, rightBValues, "RAX");
  llvm::IRBuilder<> mergeBBuilder(mergeB);
  mergeBBuilder.CreateRetVoid();

  // Move mergeB before mergeA so IR block order differs from pointer order.
  mergeB->moveBefore(mergeA);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  auto findWidePhi = [&](llvm::BasicBlock *block) -> llvm::PHINode * {
    for (llvm::Instruction &inst : *block) {
      auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
      if (phi != nullptr && phi->getType() == i16Type &&
          phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
        return phi;
      }
    }
    return nullptr;
  };
  llvm::PHINode *wideB = findWidePhi(mergeB);
  llvm::PHINode *wideA = findWidePhi(mergeA);
  return expect(summary.PhiGroupsCoalesced == 2,
                "expected two coalesced PHI groups") &&
         expect(wideB != nullptr && wideA != nullptr,
                "coalesced wide PHIs are missing") &&
         expect(wideB != nullptr &&
                    wideB->getName() == "RAX.coalesced_ssa",
                "first IR block did not receive the base coalesced name") &&
         expect(wideA != nullptr &&
                    wideA->getName().starts_with("RAX.coalesced_ssa") &&
                    wideA->getName() != "RAX.coalesced_ssa",
                "later IR block did not receive the suffixed name") &&
         verifyOk(module,
                  "module failed verifier after phi coalescing order test");
}

// Phase 0 回归（logs/20261201-01-local-ssa-deferred-interface-plan.md §1.2
// Case 3）：x86-64 低 32 位 GPR 写在提升层是两条写
//
//   notdec.partial_write.i64.i32(@RAX, %low, 0)   ; 写 EAX，[8:32) 也必须是新值
//   notdec.partial_write.i64.i32(@RAX, 0, 32)     ; 显式清 [32:64)
//
// 也就是说 [0:32) 里没有被读到的高位仍然是"写出的 0"，不是旧值。按声明宽度
// 窄化（B 模式）会把这条写改窄成 .i8，[8:32) 于是退回旧值；该模式默认关闭，所以
// 必须看不到这种声明宽度改写，且调用者对 RAX 的 64 位读必须由零扩展的返回值承载。
llvm::Value *low32ReturnedScalar(llvm::Value *value) {
  if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(value)) {
    if (insert->getNumIndices() == 1 && insert->getIndices()[0] == 0) {
      return insert->getInsertedValueOperand();
    }
  }
  return value;
}

bool sliceHasZextLow32(llvm::Value *root) {
  llvm::SmallVector<llvm::Value *, 16> worklist{root};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  unsigned budget = 32;
  while (!worklist.empty() && budget-- != 0) {
    llvm::Value *value = worklist.pop_back_val();
    if (value == nullptr || !seen.insert(value).second) {
      continue;
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
      if (zext->getType()->isIntegerTy(64) &&
          zext->getSrcTy()->isIntegerTy(32)) {
        return true;
      }
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr || llvm::isa<llvm::CallBase>(inst)) {
      continue;
    }
    for (llvm::Value *operand : inst->operand_values()) {
      worklist.push_back(operand);
    }
  }
  return false;
}

bool returnValueIsZextLow32(llvm::Function &function) {
  for (llvm::BasicBlock &block : function) {
    auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
    if (ret == nullptr || ret->getReturnValue() == nullptr) {
      continue;
    }
    if (sliceHasZextLow32(low32ReturnedScalar(ret->getReturnValue()))) {
      return true;
    }
  }
  return false;
}

bool testX64Low32WriteKeepsZeroExtension() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-x64-low32-zext", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *byteSink = new llvm::GlobalVariable(
      module, llvm::Type::getInt8Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "byte_sink");

  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rdi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *partialRead8 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), llvm::Type::getInt8Ty(context), 64, 8);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);

  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  auto emitLow32Write = [&](llvm::IRBuilder<> &builder, llvm::Value *low) {
    builder.CreateCall(partialWrite32, {rax, low, builder.getInt64(0)});
    builder.CreateCall(partialWrite32,
                       {rax, llvm::ConstantInt::get(i32, 0),
                        builder.getInt64(32)});
  };

  llvm::Function *narrowObserver = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "low32_al_observer", module);
  llvm::BasicBlock *observerEntry =
      llvm::BasicBlock::Create(context, "entry", narrowObserver);
  llvm::IRBuilder<> observerBuilder(observerEntry);
  llvm::Value *low = observerBuilder.CreateCall(
      partialRead32, {rdi, observerBuilder.getInt64(0)}, "low");
  emitLow32Write(observerBuilder, low);
  llvm::Value *al = observerBuilder.CreateCall(
      partialRead8, {rax, observerBuilder.getInt64(0)}, "al");
  observerBuilder.CreateStore(al, byteSink);
  observerBuilder.CreateRetVoid();

  llvm::Function *writer = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "low32_writer", module);
  llvm::BasicBlock *writerEntry =
      llvm::BasicBlock::Create(context, "entry", writer);
  llvm::IRBuilder<> writerBuilder(writerEntry);
  llvm::Value *writerLow = writerBuilder.CreateCall(
      partialRead32, {rdi, writerBuilder.getInt64(0)}, "low");
  emitLow32Write(writerBuilder, writerLow);
  writerBuilder.CreateRetVoid();

  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {});
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "uses_full_rax", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(writer);
  llvm::Value *after = loadRegister(callerBuilder, rax, "RAX", "after_call");
  callerBuilder.CreateRet(after);

  runThreePhaseRegisterElimination(module);
  notdec::bin2llvm::runNativeRegisterFinalCleanup(module);
  llvm::Function *rewrittenWriter = module.getFunction("low32_writer");
  llvm::Function *rewrittenCaller = module.getFunction("uses_full_rax");

  return expect(rewrittenWriter != nullptr, "low32 writer missing") &&
         expect(rewrittenCaller != nullptr, "low32 caller missing") &&
         expect(!moduleHasUsedFunctionNamed(
                    module, "notdec.partial_write.i64.i8"),
                "declared write width was narrowed") &&
         expect(!moduleHasUsedFunctionNamed(
                    module, "notdec.partial_read.i64.i8"),
                "partial read was not consumed by range SSA") &&
         expect(!hasRegisterLoad(*rewrittenCaller, "RAX"),
                "caller still reads RAX after the call") &&
         expect(returnValueIsZextLow32(*rewrittenWriter),
                "low32 writer no longer returns the zero-extended low half") &&
         verifyOk(module, "module failed verifier after low32 zero extension");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testX87Fp80StoreStillFeedsRange();
  ok &= testX87WindowShiftLoadFollowsRangeState();
  ok &= testRegisterPointerPhiLoadIsCanonicalized();
  ok &= testFsOffsetPreservedAcrossExternalCall();
  ok &= testExternalPrototypeJsonOverridesInferredArity();
  ok &= testExternalPrototypeJsonMultiRegisterReturns();
  ok &= testPinnedSignatureOverridesInference();
  ok &= testExternalPrototypeJsonOverlaysDefaultNoReturn();
  ok &= testKnownPowUsesFloatAbiSlots();
  ok &= testKnownUnaryLibmUsesFloatAbiSlots();
  ok &= testFinalCleanupDropsDeadRegisterGlobalsAndSummaryMetadata();
  ok &= testX64Low32WriteKeepsZeroExtension();
  ok &= testExternalPrototypeJsonAcceptsLongDouble();
  ok &= testExternalPrototypeJsonAcceptsVector128();
  ok &= testBuiltinMathExternalPrototypes();
  ok &= testBuiltinLibcPrototypeTableGaps();
  ok &= testBuiltinC99AndPosixExternalPrototypes();
  ok &= testBuiltinC99LibmAndWctypeSlotRewriting();
  ok &= testPoisonAggregateBaseGetsFilledFields();
  ok &= testFinalCleanupReplacesPoisonReturnValue();
  ok &= testFinalCleanupFillsOnlyUncoveredPoisonAggregateFields();
  ok &= testFinalCleanupReplacesPoisonBranchCondition();
  ok &= testFinalCleanupKeepsMetadataWhenRegisterAccessRemains();
  ok &= testFinalCleanupCountsPartialWriteResidue();
  ok &= testFinalCleanupCountsPartialReadResidue();
  ok &= testFinalCleanupDropsDeadPartialReadsAfterValueRangeLowering();
  ok &= testUnsignedAddCorrectionMagicFold();
  ok &= testSignedNegativeMagicAddXFormFold();
  ok &= testSignedDivisionSubFormFold();
  ok &= testX86_64Signed32BitAshrBeforeTruncFold();
  ok &= testX86_64Signed32BitNegativeMagicAddXWithRoundTrips();
  ok &= testUnsigned32BitAddCorrectionWithRoundTrips();
  ok &= testWrappedRoundTripUnknownMagicIsLeftAlone();
  ok &= testFinalCleanupRunsGlobalDCEForUnusedIntrinsicDeclarations();
  ok &= testFinalCleanupDropsDeadUnknownValueCalls();
  ok &= testFinalCleanupDropsUnusedUserOpPlaceholders();
  ok &= testFinalCleanupLowersValueRangeHelpers();
  ok &= testEraseDeadUnknownValueCalls();
  ok &= testAbiUndefinedValuesAreAuditedSeparately();
  ok &= testPhiCoalescingOrdersGroupsByBlockOrder();
  return ok ? 0 : 1;
}
