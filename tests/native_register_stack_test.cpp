#include "RegisterTestHarness.h"

#include "../lib/passes/register/RegisterModel.h"

#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"
#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/ValueHandle.h"

#include <limits>

namespace notdec::bin2llvm {
namespace interface_rewrite_detail {
uint64_t eraseDeadNativeFrameSaves(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<std::string, std::map<std::string, llvm::APInt>>
        &preservedCalleeSaved);
void runInterfaceSimplification(llvm::Module &module);
} // namespace interface_rewrite_detail
} // namespace notdec::bin2llvm

namespace notdec::bin2llvm {
// 单测通过 PromoteSlots=false 在提升前直接检查拆出 alloca 的对齐。
void splitNonEscapingNativeStackSlotsForTest(
    llvm::Function &function, NativeStackFrameCleanupSummary &summary,
    bool PromoteSlots);
} // namespace notdec::bin2llvm

namespace {

bool testPhiIncomingMatchesPredecessors() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-phi", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *condGlobal = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "branch_cond");

  auto *type = llvm::FunctionType::get(llvm::Type::getInt64Ty(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "branch_merge", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *cond = builder.CreateLoad(llvm::Type::getInt1Ty(context),
                                         condGlobal, "cond");
  builder.CreateCondBr(cond, left, right);
  builder.SetInsertPoint(left);
  storeRegister(builder, rax, llvm::ConstantInt::get(rax->getValueType(), 1),
                "RAX");
  builder.CreateBr(join);
  builder.SetInsertPoint(right);
  storeRegister(builder, rax, llvm::ConstantInt::get(rax->getValueType(), 2),
                "RAX");
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  llvm::LoadInst *loaded = loadRegister(builder, rax, "RAX", "merged");
  builder.CreateRet(loaded);

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("branch_merge");
  return expect(rewritten != nullptr, "branch function was not preserved") &&
         expect(!hasRegisterLoad(*rewritten, "RAX"),
                "branch load remained as raw RAX load") &&
         verifyOk(module, "module failed verifier after summary SSA PHI test");
}

bool testX87StackReturnBecomesX86Fp80ReturnSlot() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-x87-stack-return", context);
  attachTestAbi(module);

  llvm::GlobalVariable *st0 = createRegisterGlobal(
      module, "ST0", llvm::Type::getIntNTy(context, 80), 0x1100, 10);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "x87_stack_return", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(llvm::ConstantInt::get(llvm::Type::getIntNTy(context, 80),
                                             123),
                      st0);
  builder.CreateRetVoid();

  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getIntNTy(context, 80), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "st0_sink");
  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::InternalLinkage, "x87_stack_return_caller",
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
  llvm::Function *rewritten = module.getFunction("x87_stack_return");
  bool hasSt0Param = false;
  if (rewritten != nullptr) {
    for (llvm::Argument &argument : rewritten->args()) {
      hasSt0Param |= argument.getName() == "ST0";
    }
  }
  return expect(rewritten != nullptr,
                "x87 stack return function was not preserved") &&
         expect(rewritten->getReturnType()->isX86_FP80Ty(),
                "x87 ST0 store was not recovered as an x86_fp80 return slot") &&
         expect(!hasSt0Param,
                "x87 ST0 must not become a function parameter (SysV)") &&
         verifyOk(module,
                  "module failed verifier after x87 stack return test");
}

bool testDeadFrameSpillPartialReadCreatesNoEntryParam() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-dead-frame-spill-read", context);
  attachTestAbi(module);
  llvm::Type *i512 = llvm::Type::getIntNTy(context, 512);
  llvm::Type *i128 = llvm::Type::getIntNTy(context, 128);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", i512, 0x2000, 64);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128, 512, 128);

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "dead_frame_spill", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::AllocaInst *frame = calleeBuilder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 64), nullptr,
      "notdec_stack.native");
  llvm::Value *slot = calleeBuilder.CreateConstGEP1_64(
      llvm::Type::getInt8Ty(context), frame, 8, "slot");
  llvm::Value *spilled = calleeBuilder.CreateCall(
      partialRead,
      {zmm0, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "spill");
  calleeBuilder.CreateStore(spilled, slot);
  calleeBuilder.CreateRetVoid();

  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::InternalLinkage, "dead_frame_spill_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "caller_entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(callee->getFunctionType(), callee);
  callerBuilder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("dead_frame_spill");
  if (rewritten == nullptr) {
    return expect(false, "dead frame spill function was removed");
  }
  bool hasZmmParam = false;
  for (llvm::Argument &argument : rewritten->args()) {
    hasZmmParam |= argument.getName().starts_with("ZMM0");
  }
  return expect(!hasZmmParam,
                "dead frame spill still needed a ZMM0 entry parameter") &&
         expect(!moduleHasUsedFunctionNamed(module, "notdec.unknown.i128"),
                "dead frame spill created an unknown vector value") &&
         verifyOk(module,
                  "module failed verifier after dead frame spill test");
}

bool testLiveFrameSpillPartialReadKeepsValue() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-live-frame-spill-read", context);
  attachTestAbi(module);
  llvm::Type *i512 = llvm::Type::getIntNTy(context, 512);
  llvm::Type *i128 = llvm::Type::getIntNTy(context, 128);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", i512, 0x2000, 64);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, llvm::PointerType::get(context, 0), i128, 512, 128);
  auto *sink = new llvm::GlobalVariable(
      module, i128, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "live_frame_spill", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::AllocaInst *frame = calleeBuilder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 64), nullptr,
      "notdec_stack.native");
  llvm::Value *slot = calleeBuilder.CreateConstGEP1_64(
      llvm::Type::getInt8Ty(context), frame, 8, "slot");
  llvm::Value *spilled = calleeBuilder.CreateCall(
      partialRead,
      {zmm0, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "spill");
  calleeBuilder.CreateStore(spilled, slot);
  llvm::Value *reloaded = calleeBuilder.CreateLoad(i128, slot, "reloaded");
  calleeBuilder.CreateStore(reloaded, sink);
  calleeBuilder.CreateRetVoid();

  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::InternalLinkage, "live_frame_spill_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "caller_entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(callee->getFunctionType(), callee);
  callerBuilder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("live_frame_spill");
  if (rewritten == nullptr) {
    return expect(false, "live frame spill function was removed");
  }
  bool hasZmmParam = false;
  for (llvm::Argument &argument : rewritten->args()) {
    hasZmmParam |= argument.getName().starts_with("ZMM0");
  }
  bool hasUnknown = moduleHasUsedFunctionNamed(module, "notdec.unknown.i128");
  return expect(hasZmmParam || hasUnknown ||
                    functionReadsRegisterGlobal(*rewritten, zmm0),
                "live frame spill lost the vector value entirely") &&
         verifyOk(module,
                  "module failed verifier after live frame spill test");
}

bool testDirectionFlagIsZeroAtBoundaries() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-direction-flag", context);
  attachTestAbi(module);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::GlobalVariable *df = createRegisterGlobal(module, "DF", i8, 0x1200, 1);
  auto *sink = new llvm::GlobalVariable(module, i8, false,
                                        llvm::GlobalValue::ExternalLinkage,
                                        nullptr, "sink");

  auto *calleeType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {},
                                             false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "df_touch", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::StoreInst *set = calleeBuilder.CreateStore(
      llvm::ConstantInt::get(i8, 1), df); // 内部 std：可能写 1
  set->setMetadata("notdec.register.access",
                   registerAccessMetadata(context, "DF", 1));
  calleeBuilder.CreateRetVoid();

  auto *callerType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {},
                                             false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::InternalLinkage, "df_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "caller_entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::LoadInst *entryRead = callerBuilder.CreateLoad(i8, df, "df.entry");
  entryRead->setMetadata("notdec.register.access",
                         registerAccessMetadata(context, "DF", 1));
  callerBuilder.CreateStore(entryRead, sink);
  callerBuilder.CreateCall(callee->getFunctionType(), callee);
  llvm::LoadInst *afterCall = callerBuilder.CreateLoad(i8, df, "df.after");
  afterCall->setMetadata("notdec.register.access",
                         registerAccessMetadata(context, "DF", 1));
  callerBuilder.CreateStore(afterCall, sink);
  callerBuilder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("df_caller");
  if (rewritten == nullptr) {
    return expect(false, "direction flag caller was removed");
  }
  return expect(!moduleHasUsedFunctionNamed(module, "notdec.unknown.i8"),
                "direction flag became unknown at a function boundary") &&
         verifyOk(module, "module failed verifier after direction flag test");
}

bool testI386AlignedStackPointerOutgoingArgIsBound() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-aligned-stack-outgoing", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp = createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *calleeType = llvm::FunctionType::get(i32, {}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "puts", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "i386_aligned_stack_outgoing", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *espEntry = loadRegister(builder, esp, "ESP", "esp.entry", 4);
  llvm::Value *alignedEsp = builder.CreateAnd(
      espEntry, llvm::ConstantInt::get(i32, -16, true), "esp.aligned");
  storeRegister(builder, esp, alignedEsp, "ESP", 4);
  llvm::Value *argPointer =
      builder.CreateIntToPtr(alignedEsp, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(i32, 42), argPointer);
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewrittenFunction =
      module.getFunction("i386_aligned_stack_outgoing");
  llvm::CallInst *rewritten = nullptr;
  if (rewrittenFunction != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenFunction)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName() == "puts") {
        rewritten = call;
      }
    }
  }
  auto *constant =
      rewritten == nullptr || rewritten->arg_size() != 1
          ? nullptr
          : llvm::dyn_cast<llvm::ConstantInt>(rewritten->getArgOperand(0));
  return expect(rewritten != nullptr,
                "i386 aligned stack external call missing") &&
         expect(rewritten->arg_size() == 1,
                "i386 aligned stack external did not use one stack arg") &&
         expect(constant != nullptr && constant->getZExtValue() == 42,
                "i386 aligned stack arg did not bind the store") &&
         verifyOk(module,
                  "module failed verifier after aligned stack argument test");
}

bool testI386NativeFrameOutgoingStackArgIsBound() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-native-frame-outgoing-stack", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  (void)createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *calleeType = llvm::FunctionType::get(i32, {}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "puts", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "i386_native_frame_outgoing", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  auto *stackType = llvm::ArrayType::get(i8, 16);
  llvm::AllocaInst *stack =
      builder.CreateAlloca(stackType, nullptr, "notdec_stack.native");
  llvm::Value *basePointer = builder.CreateInBoundsGEP(
      i8, stack, llvm::ConstantInt::get(i32, 12), "native.arg.base");
  llvm::Value *baseInteger =
      builder.CreatePtrToInt(basePointer, i32, "native.arg.base.int");
  llvm::Value *argAddress = builder.CreateSub(
      baseInteger, llvm::ConstantInt::get(i32, 12), "native.arg.addr");
  llvm::Value *argPointer =
      builder.CreateIntToPtr(argAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(i32, 55), argPointer);
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewrittenFunction =
      module.getFunction("i386_native_frame_outgoing");
  if (!expect(rewrittenFunction != nullptr,
              "i386 native frame outgoing caller missing")) {
    return false;
  }
  llvm::CallInst *rewritten = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(rewrittenFunction)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == "puts") {
      rewritten = call;
    }
  }
  auto *constant =
      rewritten == nullptr || rewritten->arg_size() != 1
          ? nullptr
          : llvm::dyn_cast<llvm::ConstantInt>(rewritten->getArgOperand(0));
  return expect(rewritten != nullptr,
                "i386 native frame outgoing call missing") &&
         expect(rewritten->arg_size() == 1,
                "i386 native frame outgoing arg was not rewritten") &&
         expect(constant != nullptr && constant->getZExtValue() == 55,
                "i386 native frame outgoing arg did not bind the store") &&
         verifyOk(module,
                  "module failed verifier after native frame outgoing rewrite");
}

bool testI386NativeFrameLoadDoesNotBecomeStackInput() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-native-frame-load", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  (void)createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *type = llvm::FunctionType::get(i32, {}, false);
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "i386_native_frame_load", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  auto *stackType = llvm::ArrayType::get(i8, 16);
  llvm::AllocaInst *stack =
      builder.CreateAlloca(stackType, nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateInBoundsGEP(i8, stack, llvm::ConstantInt::get(i32, 0));
  llvm::LoadInst *localValue = builder.CreateLoad(i32, slot);
  builder.CreateRet(localValue);

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewrittenFunction =
      module.getFunction("i386_native_frame_load");
  return expect(rewrittenFunction != nullptr,
                "i386 native frame load function missing") &&
         expect(rewrittenFunction->arg_empty(),
                "native frame load was misclassified as stack input") &&
         verifyOk(module,
                  "module failed verifier after native frame load test");
}

bool testTrimmedInternalStackInputDoesNotLeaveBindingWarning() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-trimmed-internal-stack-warning", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp = createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);
  auto *sink = new llvm::GlobalVariable(module, i32, false,
                                        llvm::GlobalValue::ExternalLinkage,
                                        nullptr, "trimmed_stack_input_sink");

  // The callee initially has a stack+4 input, but the only caller has no
  // outgoing store for it.  Final shape refinement must remove that candidate
  // without preserving the collection phase's missing-binding warning.
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(voidType, llvm::GlobalValue::ExternalLinkage,
                             "trimmed_stack_input_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(calleeEntry);
  llvm::Value *calleeEsp = loadRegister(builder, esp, "ESP", "callee.esp", 4);
  llvm::Value *argAddress =
      builder.CreateAdd(calleeEsp, llvm::ConstantInt::get(i32, 4), "arg.addr");
  llvm::Value *argPointer =
      builder.CreateIntToPtr(argAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(builder.CreateLoad(i32, argPointer), sink);
  builder.CreateRetVoid();

  llvm::Function *caller =
      llvm::Function::Create(voidType, llvm::GlobalValue::ExternalLinkage,
                             "trimmed_stack_input_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  builder.SetInsertPoint(callerEntry);
  builder.CreateCall(voidType, callee);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewrittenCallee =
      module.getFunction("trimmed_stack_input_callee");
  llvm::CallInst *rewrittenCall = nullptr;
  if (llvm::Function *rewrittenCaller =
          module.getFunction("trimmed_stack_input_caller")) {
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == rewrittenCallee) {
        rewrittenCall = call;
      }
    }
  }

  return expect(rewrittenCallee != nullptr,
                "trimmed internal stack callee missing") &&
         expect(rewrittenCallee->arg_empty(),
                "unbound internal stack input was not trimmed") &&
         expect(rewrittenCall != nullptr && rewrittenCall->arg_empty(),
                "trimmed internal stack call kept an argument") &&
         verifyOk(module,
                  "module failed verifier after stack warning refinement");
}

bool testI386NegativeEspLoadDoesNotBecomeStackInput() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-negative-esp-local", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp = createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *type = llvm::FunctionType::get(i32, {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "negative_esp_local", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryEsp = loadRegister(builder, esp, "ESP", "entry.esp", 4);
  llvm::Value *adjustedEsp =
      builder.CreateSub(entryEsp, llvm::ConstantInt::get(i32, 32), "esp.sub");
  storeRegister(builder, esp, adjustedEsp, "ESP", 4);
  llvm::LoadInst *currentEsp =
      loadRegister(builder, esp, "ESP", "current.esp", 4);
  llvm::Value *localAddress = builder.CreateAdd(
      currentEsp, llvm::ConstantInt::get(i32, 8), "local.addr");
  llvm::Value *localPointer =
      builder.CreateIntToPtr(localAddress, llvm::PointerType::get(context, 0));
  llvm::LoadInst *localValue = builder.CreateLoad(i32, localPointer);
  builder.CreateRet(localValue);

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("negative_esp_local");
  return expect(rewritten != nullptr, "negative ESP local function missing") &&
         expect(rewritten->arg_empty(),
                "negative ESP local load became a stack parameter") &&
         verifyOk(module,
                  "module failed verifier after negative ESP local test");
}

bool testI386AlignedEspLoadDoesNotBecomeStackInput() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-aligned-esp-local", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp = createRegisterGlobal(module, "ESP", i32, 0, 4);
  (void)createRegisterGlobal(module, "EAX", i32, 0, 4);

  auto *type = llvm::FunctionType::get(i32, {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "aligned_esp_local", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryEsp = loadRegister(builder, esp, "ESP", "entry.esp", 4);
  llvm::Value *alignedEsp = builder.CreateAnd(
      entryEsp, llvm::ConstantInt::get(i32, -16, true), "esp.aligned");
  storeRegister(builder, esp, alignedEsp, "ESP", 4);
  llvm::LoadInst *currentEsp =
      loadRegister(builder, esp, "ESP", "current.esp", 4);
  llvm::Value *localAddress = builder.CreateAdd(
      currentEsp, llvm::ConstantInt::get(i32, 4), "local.addr");
  llvm::Value *localPointer =
      builder.CreateIntToPtr(localAddress, llvm::PointerType::get(context, 0));
  llvm::LoadInst *localValue = builder.CreateLoad(i32, localPointer);
  builder.CreateRet(localValue);

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("aligned_esp_local");
  return expect(rewritten != nullptr, "aligned ESP local function missing") &&
         expect(rewritten->arg_empty(),
                "aligned ESP local load became a stack parameter") &&
         verifyOk(module,
                  "module failed verifier after aligned ESP local test");
}

bool testX64AlignedRspLoadDoesNotBecomeStackInput() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-x64-aligned-rsp-local", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");

  auto *type = llvm::FunctionType::get(i64, {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "aligned_rsp_local", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryRsp = loadRegister(builder, rsp, "RSP", "entry.rsp");
  llvm::Value *alignedRsp = builder.CreateAnd(
      entryRsp, llvm::ConstantInt::get(i64, -16, true), "rsp.aligned");
  storeRegister(builder, rsp, alignedRsp, "RSP");
  llvm::LoadInst *currentRsp =
      loadRegister(builder, rsp, "RSP", "current.rsp");
  llvm::Value *localAddress = builder.CreateAdd(
      currentRsp, llvm::ConstantInt::get(i64, 8), "local.addr");
  llvm::Value *localPointer =
      builder.CreateIntToPtr(localAddress, llvm::PointerType::get(context, 0));
  llvm::LoadInst *localValue = builder.CreateLoad(i64, localPointer);
  builder.CreateRet(localValue);

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("aligned_rsp_local");
  return expect(rewritten != nullptr, "aligned RSP local function missing") &&
         expect(rewritten->arg_empty(),
                "aligned RSP local load became a stack parameter") &&
         verifyOk(module,
                  "module failed verifier after aligned RSP local test");
}

bool testKnownErrnoLocationReturnUsesI386DataLayout() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-errno-location-i386-return", context);
  module.setDataLayout("e-p:32:32");
  attachI386TestAbi(module);
  llvm::GlobalVariable *eax = createRegisterGlobal(
      module, "EAX", llvm::Type::getInt32Ty(context), 0, 4);

  auto *voidCalleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(voidCalleeType, llvm::GlobalValue::ExternalLinkage,
                             "__errno_location", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getInt32Ty(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "errno_location_i386_return_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(voidCalleeType, callee);
  llvm::LoadInst *eaxLoad = loadRegister(builder, eax, "EAX", "eax.after", 4);
  builder.CreateRet(eaxLoad);

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("__errno_location");
  function = module.getFunction("errno_location_i386_return_caller");
  llvm::CallInst *call = nullptr;
  if (function != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (candidate != nullptr && candidate->getCalledFunction() == rewritten) {
        call = candidate;
      }
    }
  }

  return expect(rewritten != nullptr, "i386 errno_location external missing") &&
         expect(rewritten->getReturnType()->isIntegerTy(32),
                "i386 errno_location did not use pointer-width return") &&
         expect(call != nullptr, "i386 errno_location call missing") &&
         expect(call->getType()->isIntegerTy(32),
                "i386 errno_location call did not use pointer-width return") &&
         verifyOk(module,
                  "module failed verifier after i386 errno_location rewrite");
}

bool testCallArgUsesPartialRangeRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-call-arg-partial-range", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "external_callee", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "call_arg_partial_range", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  builder.CreateCall(
      partialWrite,
      {rdi, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 42),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  auto summary = runThreePhaseRegisterElimination(module);
  function = module.getFunction("call_arg_partial_range");
  llvm::CallInst *call = nullptr;
  unsigned i64Phis = 0;
  if (function == nullptr) {
    return expect(false, "partial range argument function missing");
  }
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (candidate->getCalledFunction() != nullptr &&
          candidate->getCalledFunction()->getName() == "external_callee") {
        call = candidate;
      }
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getType()->isIntegerTy(64)) {
        ++i64Phis;
      }
    }
  }

  return expect(call != nullptr, "partial range argument call missing") &&
         expect(call->arg_size() == 1,
                "partial range argument call was not rewritten") &&
         expect(call->getArgOperand(0)->getType()->isIntegerTy(64),
                "partial range argument kept wrong type") &&
         expect(!hasPartialWriteCall(*function),
                "partial range argument left partial write helper") &&
         expect(i64Phis == 0,
                "partial range argument created whole-register phi") &&
         expect(summary.CallsRewritten >= 1,
                "partial range argument call was not counted as rewritten") &&
         verifyOk(module,
                  "module failed verifier after partial range argument test");
}

bool testStaticRspStackRewriteKeepsSavedRegisterEvidence() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-saved-register", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "stack_save_rbx", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::LoadInst *rbxEntry = loadRegister(builder, rbx, "RBX", "rbx.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(rbxEntry, slot);
  storeRegister(builder, rbx, llvm::ConstantInt::get(rbx->getValueType(), 42),
                "RBX");
  llvm::LoadInst *restoredRbx =
      builder.CreateLoad(rbx->getValueType(), slot, "rbx.restored");
  storeRegister(builder, rbx, restoredRbx, "RBX");
  builder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool createdAlloca = hasNamedAlloca(*function, "notdec_stack.native");
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOpts;
  demandOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  auto demand = notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOpts);
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *rbxSummary = nullptr;
  for (const auto &fn : demand.Functions) {
    if (fn.FunctionName == "stack_save_rbx") {
      auto it = fn.Registers.find("RBX");
      if (it != fn.Registers.end()) {
        rbxSummary = &it->second;
      }
    }
  }

  return expect(stackSummary.AccessesRewritten >= 1,
                "RSP stack save was not localized") &&
         expect(stackSummary.IgnoredRegisters.count("RSP") != 0,
                "RSP was not marked ignored after stack rewrite") &&
         expect(createdAlloca,
                "native stack alloca was not created") &&
         expect(rbxSummary != nullptr,
                "missing RBX summary after stack rewrite") &&
         expect(!rbxSummary->MayBeEntry.isZero() &&
                    rbxSummary->MayBeDefined.isZero(),
                "saved RBX was not preserved through native stack alloca") &&
         verifyOk(module, "module failed verifier after stack rewrite test");
}

bool testFramePointerLoadFeedsStackRewriteWithoutGlobalIgnore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-frame-pointer-stack", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "rbp_frame_stack", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *frameBase = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -32, true));
  storeRegister(builder, rbp, frameBase, "RBP");
  llvm::LoadInst *rbpLoad = loadRegister(builder, rbp, "RBP", "rbp.frame");
  llvm::Value *slotAddress = builder.CreateAdd(
      rbpLoad, llvm::ConstantInt::get(rbp->getValueType(), -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(rbp->getValueType(), 7), slot);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  return expect(summary.FramePointerLoadsReplaced == 1,
                "RBP frame load was not replaced") &&
         expect(summary.AccessesRewritten >= 1,
                "RBP-derived stack access was not localized") &&
         expect(
             summary.IgnoredRegisters.count("RBP") == 0,
             "local RBP frame-base match incorrectly ignored RBP globally") &&
         expect(hasNamedAlloca(*function, "notdec_stack.native"),
                "frame-pointer stack alloca was not created") &&
         verifyOk(module,
                  "module failed verifier after RBP stack rewrite test");
}

bool testFramePointerRewriteDoesNotHideRbpRegisterFlow() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-local-frame-pointer-ignore", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *frameFunction = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "local_rbp_frame", module);
  llvm::BasicBlock *frameEntry =
      llvm::BasicBlock::Create(context, "entry", frameFunction);
  llvm::IRBuilder<> frameBuilder(frameEntry);
  llvm::LoadInst *rspEntry =
      loadRegister(frameBuilder, rsp, "RSP", "rsp.entry");
  llvm::Value *frameBase = frameBuilder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -32, true));
  storeRegister(frameBuilder, rbp, frameBase, "RBP");
  llvm::LoadInst *rbpLoad = loadRegister(frameBuilder, rbp, "RBP", "rbp.frame");
  llvm::Value *slotAddress = frameBuilder.CreateAdd(
      rbpLoad, llvm::ConstantInt::get(rbp->getValueType(), -8, true));
  llvm::Value *slot = frameBuilder.CreateIntToPtr(
      slotAddress, llvm::PointerType::get(context, 0));
  frameBuilder.CreateStore(llvm::ConstantInt::get(rbp->getValueType(), 7),
                           slot);
  frameBuilder.CreateRetVoid();

  llvm::Function *registerFunction = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "rbp_register_flow", module);
  llvm::BasicBlock *registerEntry =
      llvm::BasicBlock::Create(context, "entry", registerFunction);
  llvm::IRBuilder<> registerBuilder(registerEntry);
  llvm::LoadInst *rdiEntry =
      loadRegister(registerBuilder, rdi, "RDI", "rdi.entry");
  storeRegister(registerBuilder, rbp, rdiEntry, "RBP");
  registerBuilder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOpts;
  demandOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  auto demand = notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOpts);
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *rdiSummary = nullptr;
  for (const auto &fn : demand.Functions) {
    if (fn.FunctionName == "rbp_register_flow") {
      auto it = fn.Registers.find("RDI");
      if (it != fn.Registers.end()) {
        rdiSummary = &it->second;
      }
    }
  }

  return expect(stackSummary.FramePointerLoadsReplaced == 1,
                "local RBP frame load was not replaced") &&
         expect(stackSummary.IgnoredRegisters.count("RBP") == 0,
                "local RBP frame use leaked into module ignored registers") &&
         expect(rdiSummary != nullptr,
                "missing RDI summary after local RBP frame rewrite") &&
         expect(!rdiSummary->MayUseEntry.isZero(),
                "RDI entry flow through ordinary RBP store was hidden") &&
         verifyOk(module, "module failed verifier after local RBP ignore test");
}

bool testSummarySSARemovesDeadStackFrameStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-dead-stack-frame-store", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "dead_stack_frame_store", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(rsp->getValueType(), 11), slot);
  builder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  function = module.getFunction("dead_stack_frame_store");
  return expect(function != nullptr, "dead stack frame function missing") &&
         expect(!hasStoreInstruction(*function),
                "dead stack-frame store remained in final IR") &&
         verifyOk(module,
                  "module failed verifier after stack-frame cleanup test");
}

bool testNativeFrameContentStoreSurvivesSummarySSA() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-native-frame-keep-alive", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");

  auto *calleeType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt64Ty(context)}, false);
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "frame_keep_alive_callee", module);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "frame_keep_alive", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -8, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 12345), slot);
  builder.CreateCall(
      callee, {slotAddress});
  builder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  function = module.getFunction("frame_keep_alive");
  if (function == nullptr) {
    return expect(false, "frame keep-alive function missing");
  }
  bool hasKeepCall = false;
  bool contentStoreKept = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      llvm::Function *called = call->getCalledFunction();
      hasKeepCall |= called != nullptr &&
                     called->getName() == "notdec.register.native_frame.keep";
      continue;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    auto *stored =
        store == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (stored != nullptr && stored->getZExtValue() == 12345) {
      contentStoreKept = true;
    }
  }

  return expect(hasKeepCall,
                "native frame was not marked address-taken for the pipeline") &&
         expect(contentStoreKept,
                "content store into a possibly-escaping frame was removed") &&
         verifyOk(module, "module failed verifier after frame keep-alive test");
}

bool testStackFrameAddressPassedToCallIsLocalized() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-frame-call-arg", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");

  auto *calleeType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt64Ty(context)}, false);
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "takes_stack_pointer", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "stack_pointer_call_arg", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *frameBase = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -64, true));
  llvm::Value *buffer = builder.CreateAdd(
      frameBase, llvm::ConstantInt::get(rsp->getValueType(), 16, true));
  builder.CreateCall(callee, {buffer});
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  llvm::CallInst *call = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      call = candidate;
    }
  }

  return expect(summary.AccessesRewritten >= 2,
                "stack-derived call argument was not localized") &&
         expect(call != nullptr, "missing call after stack rewrite") &&
         expect(
             llvm::isa<llvm::PtrToIntInst>(call->getArgOperand(0)),
             "stack call argument was not rewritten through native alloca") &&
         verifyOk(module,
                  "module failed verifier after stack call arg rewrite");
}

bool testLateStackCleanupReusesExistingNativeFrameAlloca() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-late-stack-cleanup-reuse", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "late_stack_sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage,
      "late_stack_cleanup_reuse", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  auto *stackType = llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 216);
  llvm::AllocaInst *storage =
      builder.CreateAlloca(stackType, nullptr, "notdec_stack.native");
  storage->setAlignment(llvm::Align(16));
  llvm::Value *existingSlot = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), storage,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 8));
  builder.CreateStore(llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7),
                      existingSlot);
  // Mark the existing frame as escaping so the late cleanup's slot reuse (and
  // not the non-escaping slot splitter) is what this test observes.
  auto *escapeSink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "late_stack_cleanup_escape_sink");
  builder.CreateStore(
      builder.CreatePtrToInt(existingSlot, llvm::Type::getInt64Ty(context)),
      escapeSink);

  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -208, true));
  llvm::Value *slot =
      builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(rsp->getValueType(), 11), slot);
  llvm::LoadInst *loaded =
      builder.CreateLoad(rsp->getValueType(), existingSlot);
  builder.CreateStore(loaded, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  unsigned allocaCount = 0;
  bool rawStoreUsesExistingSlot = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
      allocaCount += alloca->hasName() &&
                     alloca->getName().starts_with("notdec_stack.native");
      continue;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *stored = llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (stored != nullptr && stored->getZExtValue() == 11 &&
        store->getPointerOperand()->stripPointerCasts() == existingSlot) {
      rawStoreUsesExistingSlot = true;
    }
  }

  return expect(summary.AccessesRewritten >= 1,
                "late stack cleanup did not rewrite entry-SP access") &&
         expect(allocaCount == 1,
                "late stack cleanup created a second native frame alloca") &&
         expect(rawStoreUsesExistingSlot,
                "late stack cleanup did not reuse the existing frame slot") &&
         expect(rsp->use_empty(),
                "late stack cleanup left a dead RSP entry read") &&
         verifyOk(module, "module failed verifier after late stack cleanup");
}

bool testLateStackIntegerAccessReusesDominatedFrameSlot() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-late-stack-integer-reuse", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");

  auto *calleeType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt64Ty(context)}, false);
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "takes_stack_integer", module);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "late_stack_integer_reuse", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  // Simulate the cluster a previous rewrite left behind: the frame alloca and
  // one slot GEP at native offset -208 (frameLow -216 + 8).
  auto *stackType = llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 216);
  llvm::AllocaInst *storage =
      builder.CreateAlloca(stackType, nullptr, "notdec_stack.native");
  storage->setAlignment(llvm::Align(16));
  llvm::Value *existingSlot = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), storage,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 8));
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7), existingSlot);

  // A late entry-SP address consumed as an integer forces the cleanup to
  // materialize ptrtoint(slot) in the pointer cluster.
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(rsp->getValueType(), -208, true));
  llvm::CallInst *call = builder.CreateCall(callee, {slotAddress});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary = notdec::bin2llvm::runNativeStackFrameCleanup(module, options);
  auto *integer = llvm::dyn_cast<llvm::PtrToIntInst>(call->getArgOperand(0));

  return expect(summary.AccessesRewritten >= 1,
                "late stack cleanup did not rewrite entry-SP integer access") &&
         expect(integer != nullptr &&
                    integer->getPointerOperand()->stripPointerCasts() ==
                        existingSlot->stripPointerCasts(),
                "late stack cleanup did not reuse the existing frame slot") &&
         verifyOk(module,
                  "module failed verifier after late stack integer reuse");
}

struct CanaryXorStoreFixture {
  llvm::Function *Function = nullptr;
  llvm::GlobalVariable *Rax = nullptr;
  llvm::StoreInst *PrologueSave = nullptr;
  llvm::StoreInst *DiffStore = nullptr;
};

CanaryXorStoreFixture createCanaryXorStoreFunction(llvm::Module &module,
                                                   bool readRaxOnSuccess) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fsOffset =
      createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "canary_scratch_sink");

  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "canary_xor_store_epilogue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  auto *stack = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 24), "saved_canary_ptr");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base_save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40),
      "tls_canary_save_addr");
  llvm::Value *prologuePointer = builder.CreateIntToPtr(
      prologueAddress, llvm::PointerType::get(context, 0),
      "tls_canary_save_ptr");
  llvm::Value *prologueCanary = builder.CreateLoad(
      i64Type, prologuePointer, "tls_canary_save");
  llvm::StoreInst *prologueSave =
      builder.CreateStore(prologueCanary, slot);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, slot, "saved_canary");
  storeRegister(builder, rax, savedLoad, "RAX");
  llvm::LoadInst *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base");
  llvm::Value *tlsAddress =
      builder.CreateAdd(tlsBase, llvm::ConstantInt::get(i64Type, 40),
                        "tls_canary_addr");
  llvm::Value *tlsPointer = builder.CreateIntToPtr(
      tlsAddress, llvm::PointerType::get(context, 0), "tls_canary_ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(i64Type, tlsPointer, "tls_canary");
  llvm::Value *diff = builder.CreateXor(savedLoad, tlsCanary, "canary_diff");
  llvm::StoreInst *diffStore = storeRegister(builder, rax, diff, "RAX");

  llvm::Value *zero64 = llvm::ConstantInt::get(i64Type, 0);
  llvm::Value *one64 = llvm::ConstantInt::get(i64Type, 1);
  llvm::Value *signFlag = builder.CreateSExt(
      builder.CreateICmpSLT(diff, zero64, "sf_compare"), i8Type, "sf_value");
  storeRegister(builder, sf, signFlag, "SF", 1);
  llvm::Value *parityFlag = builder.CreateZExt(
      builder.CreateICmpEQ(builder.CreateAnd(diff, one64, "parity_low"),
                           zero64, "pf_compare"),
      i8Type, "pf_value");
  storeRegister(builder, pf, parityFlag, "PF", 1);
  llvm::Value *zeroFlag = builder.CreateZExt(
      builder.CreateICmpEQ(diff, zero64, "zf_compare"), i8Type, "zf_value");
  storeRegister(builder, zf, zeroFlag, "ZF", 1);

  llvm::Value *same =
      builder.CreateICmpEQ(savedLoad, tlsCanary, "canary_same");
  builder.CreateCondBr(same, success, failBlock);

  builder.SetInsertPoint(success);
  if (readRaxOnSuccess) {
    llvm::LoadInst *observable =
        loadRegister(builder, rax, "RAX", "canary_diff_out");
    builder.CreateStore(observable, sink);
  }
  builder.CreateRetVoid();

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  CanaryXorStoreFixture fixture;
  fixture.Function = function;
  fixture.Rax = rax;
  fixture.PrologueSave = prologueSave;
  fixture.DiffStore = diffStore;
  return fixture;
}

unsigned countInstructionsWithOpcode(const llvm::Function &function,
                                     unsigned opcode) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (inst.getOpcode() == opcode) {
      ++count;
    }
  }
  return count;
}

bool testStackCanaryXorRegisterStoreIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-xor-store-remove", context);
  attachTestAbi(module);
  CanaryXorStoreFixture fixture = createCanaryXorStoreFunction(module, false);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "canary xor register store check was not removed") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "canary xor register store kept the fail call") &&
         expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "canary xor register store kept the FS_OFFSET load") &&
         expect(!hasRegisterStore(*fixture.Function, "RAX"),
                "canary xor register store kept a RAX write") &&
         expect(countStoresTo(*fixture.Function, fixture.Rax) == 0,
                "canary xor register store kept a raw RAX store") &&
         expect(countInstructionsWithOpcode(*fixture.Function,
                                            llvm::Instruction::Xor) == 0,
                "canary xor register store kept the xor") &&
         verifyOk(module,
                  "module failed verifier after canary xor store removal");
}

bool testStackCanaryXorRegisterStoreKeptWhenRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-xor-store-keep", context);
  attachTestAbi(module);
  CanaryXorStoreFixture fixture = createCanaryXorStoreFunction(module, true);
  llvm::WeakTrackingVH diffStoreHandle(fixture.DiffStore);
  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "readable canary scratch register check was not removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(diffStoreHandle) !=
                    nullptr,
                "observable canary diff store was incorrectly removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(prologueSaveHandle) ==
                    nullptr,
                "canary prologue save was kept after the live diff store "
                "was zeroed and the slot load became dead") &&
         verifyOk(module,
                  "module failed verifier after kept canary xor store");
}

bool testStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-remove", context);
  attachTestAbi(module);
  llvm::Function *function =
      createStackCanaryCheckFunction(module, 40, false, false);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "stack canary check was not counted as removed") &&
         expect(summary.FailBlocksRemoved == 1,
                "stack canary fail block was not counted as removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "stack canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "stack canary FS_OFFSET load was kept") &&
         verifyOk(module, "module failed verifier after stack canary removal");
}

bool testI386GsStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i386-gs-stack-canary-remove", context);
  module.setDataLayout("e-p:32:32");
  attachI386TestAbi(module);
  llvm::Function *function = createStackCanaryCheckFunction(
      module, 20, false, false, false, false, "GS_OFFSET", 4);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "i386 GS stack canary check was not counted as removed") &&
         expect(summary.FailBlocksRemoved == 1,
                "i386 GS stack canary fail block was not counted as removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "i386 GS stack canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "GS_OFFSET"),
                "i386 GS stack canary GS_OFFSET load was kept") &&
         verifyOk(module,
                  "module failed verifier after i386 GS canary removal");
}

bool testAArch64GlobalStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-aarch64-global-stack-canary-remove",
                      context);
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *guard = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "__stack_chk_guard");
  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "aarch64_global_stack_canary_epilogue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  auto *stack = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 24),
      "saved_canary_ptr");
  llvm::LoadInst *prologueGuard =
      builder.CreateLoad(i64Type, guard, "prologue_guard");
  prologueGuard->setAlignment(llvm::Align(1));
  llvm::StoreInst *prologueSave =
      builder.CreateStore(prologueGuard, slot);
  prologueSave->setAlignment(llvm::Align(1));
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, slot, "saved_canary");
  savedLoad->setAlignment(llvm::Align(1));
  llvm::LoadInst *checkGuard =
      builder.CreateLoad(i64Type, guard, "check_guard");
  checkGuard->setAlignment(llvm::Align(1));
  llvm::Value *equal = builder.CreateICmpEQ(savedLoad, checkGuard,
                                            "canary_equal");
  builder.CreateCondBr(equal, success, failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  unsigned guardLoads = 0;
  unsigned savedSlotAccesses = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == guard) {
        ++guardLoads;
      }
      if (load->getPointerOperand()->stripPointerCasts() == slot) {
        ++savedSlotAccesses;
      }
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand()->stripPointerCasts() == slot) {
        ++savedSlotAccesses;
      }
    }
  }
  return expect(summary.CanaryChecksRemoved == 1,
                "AArch64 global canary check was not counted as removed") &&
         expect(summary.FailBlocksRemoved == 1,
                "AArch64 global canary fail block was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "AArch64 global canary fail call was kept") &&
         expect(guardLoads == 0,
                "AArch64 __stack_chk_guard load was kept") &&
         expect(savedSlotAccesses == 0,
                "AArch64 saved canary slot access was kept") &&
         expect(function->size() == 2,
                "AArch64 global canary fail block survived") &&
         verifyOk(module,
                  "module failed verifier after AArch64 global canary removal");
}

bool testAArch64DualZeroFlagCanaryVariantIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-aarch64-dual-zero-flag-canary", context);
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *guard = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "__stack_chk_guard");
  llvm::GlobalVariable *tmpZR =
      createRegisterGlobal(module, "tmpZR", i8Type, 0, 1);
  llvm::GlobalVariable *zr = createRegisterGlobal(module, "ZR", i8Type, 0, 1);
  llvm::GlobalVariable *x30 = createRegisterGlobal(module, "x30");
  llvm::GlobalVariable *x21 = createRegisterGlobal(module, "x21");
  llvm::GlobalVariable *x22 = createRegisterGlobal(module, "x22");
  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "aarch64_dual_zero_flag_canary_epilogue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  auto *stack = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 96), nullptr, "notdec_stack.native");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 24),
      "saved_canary_ptr");
  llvm::Value *savedX21Ptr = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 64), "saved_x21_ptr");
  llvm::Value *savedX22Ptr = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 72), "saved_x22_ptr");
  llvm::LoadInst *prologueGuard =
      builder.CreateLoad(i64Type, guard, "prologue_guard");
  prologueGuard->setAlignment(llvm::Align(1));
  llvm::StoreInst *prologueSave = builder.CreateStore(prologueGuard, slot);
  prologueSave->setAlignment(llvm::Align(1));
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, slot, "saved_canary");
  savedLoad->setAlignment(llvm::Align(1));
  llvm::LoadInst *checkGuard =
      builder.CreateLoad(i64Type, guard, "check_guard");
  checkGuard->setAlignment(llvm::Align(1));
  llvm::Value *equal =
      builder.CreateICmpEQ(savedLoad, checkGuard, "canary_equal");
  llvm::Value *wide = builder.CreateZExt(equal, i8Type, "canary_equal_i8");
  storeRegister(builder, tmpZR, wide, "tmpZR", 1);
  storeRegister(builder, zr, wide, "ZR", 1);
  builder.CreateCondBr(equal, success, failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();

  builder.SetInsertPoint(failBlock);
  llvm::LoadInst *x21Value = loadRegister(builder, x21, "x21", "x21_fail");
  llvm::LoadInst *x22Value = loadRegister(builder, x22, "x22", "x22_fail");
  builder.CreateStore(x21Value, savedX21Ptr);
  builder.CreateStore(x22Value, savedX22Ptr);
  storeRegister(builder, x30, llvm::ConstantInt::get(i64Type, 28192), "x30");
  builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool guardLoadKept = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      guardLoadKept |= load->getPointerOperand()->stripPointerCasts() == guard;
    }
  }
  return expect(summary.CanaryChecksRemoved == 1,
                "AArch64 dual-zero-flag canary check was not removed") &&
         expect(summary.FailBlocksRemoved == 1,
                "AArch64 dual-zero-flag canary fail block was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "AArch64 dual-zero-flag canary fail call was kept") &&
         expect(countStoresTo(*function, tmpZR) == 0,
                "AArch64 tmpZR canary flag store was kept") &&
         expect(countStoresTo(*function, zr) == 0,
                "AArch64 ZR canary flag store was kept") &&
         expect(countStoresTo(*function, x30) == 0,
                "AArch64 fail-block x30 setup store was kept") &&
         expect(!guardLoadKept,
                "AArch64 __stack_chk_guard load was kept") &&
         expect(!hasRegisterLoad(*function, "x21") &&
                    !hasRegisterLoad(*function, "x22"),
                "AArch64 fail-block callee-saved register loads were kept") &&
         expect(function->size() == 2,
                "AArch64 dual-zero-flag fail block survived") &&
         verifyOk(module,
                  "module failed verifier after AArch64 dual-zero-flag "
                  "canary removal");
}

bool testAArch64CanaryFailBlockExternalGlobalStoreIsKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-aarch64-canary-fail-global-store", context);
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *guard = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "__stack_chk_guard");
  auto *externalFlag = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "external_flag");
  llvm::GlobalVariable *tmpZR =
      createRegisterGlobal(module, "tmpZR", i8Type, 0, 1);
  llvm::GlobalVariable *zr = createRegisterGlobal(module, "ZR", i8Type, 0, 1);
  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "aarch64_canary_fail_external_global_store", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  auto *stack = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 24),
      "saved_canary_ptr");
  llvm::LoadInst *prologueGuard =
      builder.CreateLoad(i64Type, guard, "prologue_guard");
  prologueGuard->setAlignment(llvm::Align(1));
  llvm::StoreInst *prologueSave = builder.CreateStore(prologueGuard, slot);
  prologueSave->setAlignment(llvm::Align(1));
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, slot, "saved_canary");
  savedLoad->setAlignment(llvm::Align(1));
  llvm::LoadInst *checkGuard =
      builder.CreateLoad(i64Type, guard, "check_guard");
  checkGuard->setAlignment(llvm::Align(1));
  llvm::Value *equal =
      builder.CreateICmpEQ(savedLoad, checkGuard, "canary_equal");
  llvm::Value *wide = builder.CreateZExt(equal, i8Type, "canary_equal_i8");
  storeRegister(builder, tmpZR, wide, "tmpZR", 1);
  storeRegister(builder, zr, wide, "ZR", 1);
  builder.CreateCondBr(equal, success, failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();

  builder.SetInsertPoint(failBlock);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), externalFlag);
  builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "AArch64 canary fail block with external global store was "
                "incorrectly removed") &&
         expect(summary.FailBlocksRemoved == 0,
                "AArch64 canary fail block with external global store was "
                "counted as removed") &&
         expect(hasCallTo(*function, "__stack_chk_fail"),
                "AArch64 canary fail call with external global store was "
                "removed") &&
         expect(countStoresTo(*function, externalFlag) == 1,
                "AArch64 canary fail block external global store was removed") &&
         expect(countStoresTo(*function, tmpZR) == 1 &&
                    countStoresTo(*function, zr) == 1,
                "AArch64 canary flag stores were removed despite fail side "
                "effect") &&
         verifyOk(module,
                  "module failed verifier after AArch64 fail side-effect test");
}

bool testDeadStackCanaryFailThunkIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-fail-thunk-remove", context);
  attachTestAbi(module);
  llvm::Function *function =
      createStackCanaryCheckFunction(module, 40, false, false);
  llvm::Function *directFail = module.getFunction("__stack_chk_fail");
  if (directFail == nullptr) {
    return expect(false, "direct stack check fail declaration missing");
  }

  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failThunk =
      llvm::Function::Create(failType, llvm::GlobalValue::InternalLinkage,
                             "notdec_native_4430", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", failThunk);
  llvm::IRBuilder<> thunkBuilder(entry);
  thunkBuilder.CreateCall(directFail->getFunctionType(), directFail, {});
  thunkBuilder.CreateUnreachable();

  bool rewired = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() == directFail) {
      call->setCalledFunction(failThunk->getFunctionType(), failThunk);
      rewired = true;
    }
  }
  if (!rewired) {
    return expect(false, "stack canary fail call was not rewired to thunk");
  }

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "thunk stack canary check was not removed") &&
         expect(summary.FailFunctionsRemoved == 1,
                "dead stack canary fail thunk was not counted as removed") &&
         expect(!moduleHasFunctionNamed(module, "notdec_native_4430"),
                "dead stack canary fail thunk was kept") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "stack canary fail thunk call was kept") &&
         verifyOk(module,
                  "module failed verifier after stack canary fail thunk test");
}

bool testStackCanaryPrologueSaveIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-prologue-save-remove", context);
  attachTestAbi(module);
  llvm::Function *function =
      createStackCanaryCheckFunction(module, 40, false, false, false, true);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "stack canary check with prologue save was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "stack canary fail call with prologue save was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "stack canary prologue FS_OFFSET load was kept") &&
         verifyOk(module,
                  "module failed verifier after canary prologue save removal");
}

bool testStackCanaryZextConditionIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-zext-remove", context);
  attachTestAbi(module);
  llvm::Function *function =
      createStackCanaryCheckFunction(module, 40, true, false);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "zext stack canary check was not counted as removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "zext stack canary fail call was kept") &&
         verifyOk(module,
                  "module failed verifier after zext stack canary removal");
}

bool testStackCanaryMaskedSavedLoadIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-masked-saved-remove", context);
  attachTestAbi(module);
  llvm::Function *function =
      createStackCanaryCheckFunction(module, 40, false, false, true);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "masked saved stack canary check was not counted as removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "masked saved stack canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "masked saved stack canary FS_OFFSET load was kept") &&
         verifyOk(module,
                  "module failed verifier after masked stack canary removal");
}

bool testStackCanaryFailSideEffectIsKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-side-effect", context);
  attachTestAbi(module);
  llvm::Function *function =
      createStackCanaryCheckFunction(module, 40, false, true);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "side-effecting fail block was incorrectly removed") &&
         expect(hasCallTo(*function, "__stack_chk_fail"),
                "side-effecting stack canary fail call was removed") &&
         verifyOk(module,
                  "module failed verifier after side-effecting canary test");
}

bool testStackCanaryWrongFsOffsetIsKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-wrong-offset", context);
  attachTestAbi(module);
  llvm::Function *function =
      createStackCanaryCheckFunction(module, 32, false, false);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "non-FS:0x28 canary-like check was incorrectly removed") &&
         expect(hasCallTo(*function, "__stack_chk_fail"),
                "non-FS:0x28 stack check fail call was removed") &&
         verifyOk(module, "module failed verifier after wrong-offset test");
}

bool testRawRspStackCanaryCheckIsRemovedAfterStackCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-raw-rsp", context);
  attachTestAbi(module);
  llvm::Function *function = createRawRspStackCanaryCheckFunction(module);
  std::string fnName = function->getName().str();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  function = module.getFunction(fnName);
  return expect(function != nullptr, "raw RSP canary function missing") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "raw RSP stack canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "raw RSP stack canary FS_OFFSET load was kept") &&
         verifyOk(module,
                  "module failed verifier after raw RSP stack canary test");
}

bool testRawRspZfStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-raw-rsp-zf", context);
  attachTestAbi(module);
  llvm::Function *function = createRawRspZfStackCanaryCheckFunction(module);
  std::string fnName = function->getName().str();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  function = module.getFunction(fnName);
  return expect(function != nullptr, "raw RSP ZF canary function missing") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "raw RSP ZF stack canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "raw RSP ZF stack canary FS_OFFSET load was kept") &&
         expect(!hasRegisterLoad(*function, "ZF"),
                "raw RSP ZF stack canary flag load was kept") &&
         verifyOk(module,
                  "module failed verifier after raw RSP ZF stack canary test");
}

bool testPhiFsBaseStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-phi-fs", context);
  attachTestAbi(module);
  llvm::Function *function = createPhiFsBaseStackCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "PHI FS stack canary check was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "PHI FS stack canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "PHI FS stack canary FS_OFFSET load was kept") &&
         verifyOk(module,
                  "module failed verifier after PHI FS stack canary test");
}

bool testZeroBaseStackCanaryCheckIsKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-zero-base", context);
  attachTestAbi(module);
  llvm::Function *function = createZeroBaseStackCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "zero-base stack canary check was incorrectly removed") &&
         expect(hasCallTo(*function, "__stack_chk_fail"),
                "zero-base stack canary fail call was incorrectly removed") &&
         verifyOk(module,
                  "module failed verifier after zero-base stack canary test");
}

bool testSharedFailStackCanaryChecksAreRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-shared-fail", context);
  attachTestAbi(module);
  llvm::Function *function = createSharedFailStackCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 2,
                "shared-fail stack canary checks were not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "shared-fail stack canary fail call was kept") &&
         verifyOk(module,
                  "module failed verifier after shared-fail canary test");
}

bool testMixedFailPredecessorKeepsNonCanaryFailPath() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-mixed-fail", context);
  attachTestAbi(module);
  llvm::Function *function =
      createMixedFailPredecessorStackCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "mixed-fail canary predecessor was not removed") &&
         expect(summary.FailBlocksRemoved == 0,
                "mixed-fail block with non-canary predecessor was removed") &&
         expect(hasCallTo(*function, "__stack_chk_fail"),
                "mixed-fail non-canary fail call was removed") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "mixed-fail canary FS_OFFSET load was kept") &&
         verifyOk(module,
                  "module failed verifier after mixed-fail canary test");
}

bool testPhiFsCanaryAddressStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-phi-address", context);
  attachTestAbi(module);
  llvm::Function *function =
      createPhiFsCanaryAddressStackCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "PHI FS canary address check was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "PHI FS canary address fail call was kept") &&
         verifyOk(module,
                  "module failed verifier after PHI canary address test");
}

bool testSelfPhiFsCanaryAddressStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-self-phi-address", context);
  attachTestAbi(module);
  llvm::Function *function =
      createSelfPhiFsCanaryAddressStackCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "self-PHI FS canary address check was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "self-PHI FS canary address fail call was kept") &&
         verifyOk(module,
                  "module failed verifier after self-PHI canary address test");
}

bool testSelfPhiFsBaseStackCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-canary-self-phi-base", context);
  attachTestAbi(module);
  llvm::Function *function =
      createSelfPhiFsBaseStackCanaryCheckFunction(module);
  std::string fnName = function->getName().str();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction(fnName);
  return expect(function != nullptr, "self-PHI FS base canary function missing") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "self-PHI FS base canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "self-PHI FS base canary FS_OFFSET load was kept") &&
         verifyOk(module,
                  "module failed verifier after self-PHI canary base test");
}

bool testKnownSqrtlUsesLongDoubleStackAndSt0() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-sqrtl-long-double-abi", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);

  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  auto *sink = new llvm::GlobalVariable(
      module, i80, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "sqrtl_result_sink");

  auto *oldSqrtlType = llvm::FunctionType::get(i64, {}, false);
  llvm::Function *sqrtlFunction = llvm::Function::Create(
      oldSqrtlType, llvm::GlobalValue::ExternalLinkage, "sqrtl", module);
  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "sqrtl_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspValue = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *frameBase = builder.CreateSub(
      rspValue, llvm::ConstantInt::get(i64, 32), "frame.base");
  storeRegister(builder, rsp, frameBase, "RSP");
  llvm::Value *argPointer = builder.CreateIntToPtr(
      frameBase, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(i80, 42), argPointer);
  builder.CreateCall(oldSqrtlType, sqrtlFunction);
  llvm::Value *result = loadRegister(builder, st0, "ST0", "sqrtl.result", 10);
  builder.CreateStore(result, sink);
  builder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);
  llvm::Function *rewrittenSqrtl = module.getFunction("sqrtl");
  llvm::Function *rewrittenCaller = module.getFunction("sqrtl_caller");
  llvm::CallInst *rewrittenCall = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == rewrittenSqrtl) {
        rewrittenCall = call;
      }
    }
  }

  bool argumentPreservesI80Bits = false;
  if (rewrittenCall != nullptr && rewrittenCall->arg_size() == 1) {
    llvm::Value *argument = rewrittenCall->getArgOperand(0);
    if (auto *bitcast = llvm::dyn_cast<llvm::BitCastInst>(argument)) {
      argumentPreservesI80Bits =
          bitcast->getOperand(0)->getType()->isIntegerTy(80);
    } else if (auto *constant = llvm::dyn_cast<llvm::ConstantFP>(argument)) {
      argumentPreservesI80Bits =
          constant->getValueAPF().bitcastToAPInt() == llvm::APInt(80, 42);
    }
  }

  return expect(rewrittenSqrtl != nullptr, "sqrtl declaration missing") &&
         expect(rewrittenSqrtl->getReturnType()->isX86_FP80Ty(),
                "sqrtl return was not rewritten to x86_fp80") &&
         expect(rewrittenSqrtl->arg_size() == 1 &&
                    rewrittenSqrtl->getArg(0)->getType()->isX86_FP80Ty(),
                "sqrtl parameter was not rewritten to x86_fp80") &&
         expect(rewrittenCall != nullptr &&
                    rewrittenCall->getType()->isX86_FP80Ty(),
                "sqrtl call return was not rewritten to x86_fp80") &&
         expect(rewrittenCall != nullptr && !rewrittenCall->isTailCall(),
                "sqrtl normal call was marked as tail call") &&
         expect(argumentPreservesI80Bits,
                "sqrtl stack argument did not preserve the i80 payload") &&
         expect(rewrittenCaller != nullptr &&
                    !hasRegisterLoad(*rewrittenCaller, "ST0"),
                "sqrtl return left a raw ST0 load") &&
         verifyOk(module,
                  "module failed verifier after sqrtl long double rewrite");
}

bool testKnownSqrtlTailJumpUsesEntryStackOffsetAndPreservesTailMarker() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-sqrtl-tail-jump-long-double-abi", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);

  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "ST0", i80, 0x1100, 10);

  auto *oldSqrtlType = llvm::FunctionType::get(i64, {}, false);
  llvm::Function *sqrtlFunction = llvm::Function::Create(
      oldSqrtlType, llvm::GlobalValue::ExternalLinkage, "sqrtl", module);
  auto *callerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::ExternalLinkage, "sqrtl_tail_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspValue = loadRegister(builder, rsp, "RSP", "rsp.entry");
  storeRegister(builder, rsp, rspValue, "RSP");
  llvm::Value *argAddress = builder.CreateAdd(
      rspValue, llvm::ConstantInt::get(i64, 8), "sqrtl.arg.addr");
  llvm::Value *argPointer = builder.CreateIntToPtr(
      argAddress, llvm::PointerType::get(context, 0));
  builder.CreateStore(llvm::ConstantInt::get(i80, 42), argPointer);
  llvm::CallInst *sqrtlCall = builder.CreateCall(oldSqrtlType, sqrtlFunction);
  sqrtlCall->setTailCallKind(llvm::CallInst::TCK_Tail);
  builder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  runThreePhaseRegisterElimination(module, localOpts, rewriteOpts);

  llvm::Function *rewrittenSqrtl = module.getFunction("sqrtl");
  llvm::Function *rewrittenCaller = module.getFunction("sqrtl_tail_caller");
  llvm::CallInst *rewrittenCall = nullptr;
  if (rewrittenCaller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(rewrittenCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == rewrittenSqrtl) {
        rewrittenCall = call;
      }
    }
  }

  bool argumentPreservesI80Bits = false;
  if (rewrittenCall != nullptr && rewrittenCall->arg_size() == 1) {
    llvm::Value *argument = rewrittenCall->getArgOperand(0);
    if (auto *bitcast = llvm::dyn_cast<llvm::BitCastInst>(argument)) {
      llvm::Value *source = bitcast->getOperand(0);
      argumentPreservesI80Bits = source->getType()->isIntegerTy(80);
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(source)) {
        argumentPreservesI80Bits =
            constant->getValue() == llvm::APInt(80, 42);
      }
    } else if (auto *constant = llvm::dyn_cast<llvm::ConstantFP>(argument)) {
      argumentPreservesI80Bits =
          constant->getValueAPF().bitcastToAPInt() == llvm::APInt(80, 42);
    }
  }

  return expect(rewrittenSqrtl != nullptr, "sqrtl tail declaration missing") &&
         expect(rewrittenSqrtl->getReturnType()->isX86_FP80Ty(),
                "sqrtl tail return was not rewritten to x86_fp80") &&
         expect(rewrittenSqrtl->arg_size() == 1 &&
                    rewrittenSqrtl->getArg(0)->getType()->isX86_FP80Ty(),
                "sqrtl tail parameter was not rewritten to x86_fp80") &&
         expect(rewrittenCall != nullptr &&
                    rewrittenCall->getType()->isX86_FP80Ty(),
                "sqrtl tail call return was not rewritten to x86_fp80") &&
         expect(rewrittenCall != nullptr && rewrittenCall->isTailCall(),
                "sqrtl tail call lost its tail marker") &&
         expect(argumentPreservesI80Bits,
                "sqrtl tail stack argument did not preserve the i80 payload") &&
         verifyOk(module,
                  "module failed verifier after sqrtl tail jump rewrite");
}

bool testFramePointerLoadFoldsAcrossLoop() {
  llvm::LLVMContext context;
  llvm::Module module("frame-pointer-loop", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "frame_pointer_loop", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  // 序言：RBP = RSP（编译器里的 mov rbp, rsp）。按编译器模型，RBP 在这个
  // 函数里整函数都是帧基址。
  llvm::Value *stackPointer = loadRegister(builder, rsp, "RSP", "sp");
  storeRegister(builder, rbp, stackPointer, "RBP");
  builder.CreateBr(loop);

  // 循环体里的 load @RBP 必须折成序言存进去的值，而不是留在 IR 里当入口读。
  builder.SetInsertPoint(loop);
  llvm::Value *frame = loadRegister(builder, rbp, "RBP", "frame");
  builder.CreateStore(frame, sink);
  builder.CreateCondBr(llvm::ConstantInt::getFalse(context), loop, exit);

  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);

  return expect(!hasRegisterLoad(*function, "RBP"),
                "frame pointer load in a loop was not folded") &&
         verifyOk(module,
                  "module failed verifier after frame pointer loop fold");
}

bool testFramePointerLoadAfterRestoreIsKept() {
  llvm::LLVMContext context;
  llvm::Module module("frame-pointer-restore", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "frame_pointer_restore",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *restore =
      llvm::BasicBlock::Create(context, "restore", function);
  llvm::BasicBlock *after =
      llvm::BasicBlock::Create(context, "after", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *slot =
      builder.CreateAlloca(llvm::Type::getInt64Ty(context), nullptr, "slot");
  llvm::Value *stackPointer = loadRegister(builder, rsp, "RSP", "sp");
  storeRegister(builder, rbp, stackPointer, "RBP");
  builder.CreateBr(restore);

  // 收尾恢复：RBP 被写回调用方的值，之后再读 RBP 就不是帧基址了。
  builder.SetInsertPoint(restore);
  llvm::Value *saved = builder.CreateLoad(llvm::Type::getInt64Ty(context),
                                          slot, "saved");
  storeRegister(builder, rbp, saved, "RBP");
  builder.CreateBr(after);

  builder.SetInsertPoint(after);
  llvm::Value *frame = loadRegister(builder, rbp, "RBP", "frame");
  builder.CreateStore(frame, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);

  return expect(hasRegisterLoad(*function, "RBP"),
                "frame pointer load after the restore was folded") &&
         verifyOk(module,
                  "module failed verifier after frame pointer restore test");
}

bool testTwoFramePointerSettersAreNotFolded() {
  llvm::LLVMContext context;
  llvm::Module module("frame-pointer-two-setters", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "condition");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage,
      "frame_pointer_two_setters", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  // 两次"设置"（互不支配）：编译器模型里不该出现（帧指针整函数只有一次
  // 序言设置），保守起见不折任何 load。
  llvm::IRBuilder<> builder(entry);
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  builder.CreateCondBr(cond, left, right);

  builder.SetInsertPoint(left);
  llvm::Value *leftSp = loadRegister(builder, rsp, "RSP", "left.sp");
  storeRegister(builder, rbp, leftSp, "RBP");
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  llvm::Value *rightSp = loadRegister(builder, rsp, "RSP", "right.sp");
  storeRegister(builder, rbp, rightSp, "RBP");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *frame = loadRegister(builder, rbp, "RBP", "frame");
  builder.CreateStore(frame, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);

  return expect(hasRegisterLoad(*function, "RBP"),
                "load after two frame pointer setters was folded") &&
         verifyOk(module,
                  "module failed verifier after two setter frame test");
}

// fortune FUN_5270 lowers `sub reg, fs:0x28` into three independent TLS canary
// loads plus a scalar sub.  The CF/OF parts are projected from a separate
// `icmp ult` and `llvm.ssub.with.overflow`; both must die with the canary check
// so the saved-load slot and the prologue canary save become dead as well.
bool testStackCanarySubWithCfOfFlagsIsFullyRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-sub-cf-of", context);
  attachTestAbi(module);

  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fsOffset =
      createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *cf = createRegisterGlobal(module, "CF", i8Type, 0, 1);
  llvm::GlobalVariable *of = createRegisterGlobal(module, "OF", i8Type, 0, 1);
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);

  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "canary_sub_cf_of_epilogue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  auto *stack = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 24), "saved_canary_ptr");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base_save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40),
      "tls_canary_save_addr");
  llvm::Value *prologuePointer = builder.CreateIntToPtr(
      prologueAddress, llvm::PointerType::get(context, 0),
      "tls_canary_save_ptr");
  llvm::Value *prologueCanary = builder.CreateLoad(
      i64Type, prologuePointer, "tls_canary_save");
  llvm::StoreInst *prologueSave =
      builder.CreateStore(prologueCanary, slot);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, slot, "saved_canary");
  auto loadTlsCanary = [&](const char *baseName, const char *addressName,
                           const char *pointerName, const char *canaryName) {
    llvm::LoadInst *base =
        loadRegister(builder, fsOffset, "FS_OFFSET", baseName);
    llvm::Value *address = builder.CreateAdd(
        base, llvm::ConstantInt::get(i64Type, 40), addressName);
    llvm::Value *pointer = builder.CreateIntToPtr(
        address, llvm::PointerType::get(context, 0), pointerName);
    return builder.CreateLoad(i64Type, pointer, canaryName);
  };
  llvm::LoadInst *subCanary = loadTlsCanary(
      "fs_base_sub", "tls_sub_addr", "tls_sub_ptr", "tls_canary_sub");
  llvm::LoadInst *cfCanary = loadTlsCanary(
      "fs_base_cf", "tls_cf_addr", "tls_cf_ptr", "tls_canary_cf");
  llvm::LoadInst *ofCanary = loadTlsCanary(
      "fs_base_of", "tls_of_addr", "tls_of_ptr", "tls_canary_of");

  llvm::Value *diff = builder.CreateSub(savedLoad, subCanary, "canary_sub");
  storeRegister(builder, rax, diff, "RAX");

  llvm::Value *zero64 = llvm::ConstantInt::get(i64Type, 0);
  llvm::Value *one64 = llvm::ConstantInt::get(i64Type, 1);
  llvm::Value *signFlag = builder.CreateSExt(
      builder.CreateICmpSLT(diff, zero64, "sf_compare"), i8Type, "sf_value");
  storeRegister(builder, sf, signFlag, "SF", 1);
  llvm::Value *parityFlag = builder.CreateZExt(
      builder.CreateICmpEQ(builder.CreateAnd(diff, one64, "parity_low"),
                           zero64, "pf_compare"),
      i8Type, "pf_value");
  storeRegister(builder, pf, parityFlag, "PF", 1);

  llvm::Value *carry = builder.CreateICmpULT(savedLoad, cfCanary, "cf_compare");
  storeRegister(builder, cf, builder.CreateZExt(carry, i8Type, "cf_value"),
                "CF", 1);

  llvm::Function *overflowDeclaration = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::ssub_with_overflow, {i64Type});
  llvm::CallInst *overflow = builder.CreateCall(
      overflowDeclaration, {savedLoad, ofCanary}, "of_overflow");
  llvm::Value *overflowBit =
      builder.CreateExtractValue(overflow, 1, "of_bit");
  storeRegister(builder, of,
                builder.CreateZExt(overflowBit, i8Type, "of_value"), "OF", 1);

  llvm::Value *same =
      builder.CreateICmpEQ(savedLoad, subCanary, "canary_same");
  builder.CreateCondBr(same, success, failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  llvm::WeakTrackingVH prologueSaveHandle(prologueSave);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "canary sub CF/OF check was not removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(prologueSaveHandle) ==
                    nullptr,
                "canary sub CF/OF prologue save was kept") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "canary sub CF/OF kept the fail call") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "canary sub CF/OF kept an FS_OFFSET load") &&
         expect(!hasRegisterStore(*function, "RAX"),
                "canary sub CF/OF kept a RAX write") &&
         expect(!hasRegisterStore(*function, "CF"),
                "canary sub CF/OF kept a CF write") &&
         expect(!hasRegisterStore(*function, "OF"),
                "canary sub CF/OF kept an OF write") &&
         expect(!hasRegisterStore(*function, "SF"),
                "canary sub CF/OF kept an SF write") &&
         expect(!hasRegisterStore(*function, "PF"),
                "canary sub CF/OF kept a PF write") &&
         verifyOk(module,
                  "module failed verifier after canary sub CF/OF removal");
}

// 只有序言 TLS canary 保存、没有可识别尾声检查时，孤儿保存和它的 TLS load
// 应被回收；同一槽仍有活跃读者时必须原样保留。
bool testOrphanPrologueCanaryStoreIsErasedWithoutEpilogueCheck() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-orphan-canary-prologue", context);
  attachTestAbi(module);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "orphan_canary_sink");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  auto build = [&](llvm::StringRef name, bool keepReader) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    llvm::Value *tlsBase =
        loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
    llvm::Value *canaryAddress =
        builder.CreateAdd(tlsBase, llvm::ConstantInt::get(i64Type, 40),
                          "tls.canary.addr");
    llvm::Value *canaryPointer =
        builder.CreateIntToPtr(canaryAddress, ptrType, "tls.canary.ptr");
    llvm::LoadInst *canary =
        builder.CreateLoad(i64Type, canaryPointer, "tls.canary");
    llvm::Value *savedPointer = builder.CreateConstGEP1_64(
        i8Type, frame, 24, "saved.canary.ptr");
    builder.CreateStore(canary, savedPointer);
    if (keepReader) {
      llvm::Value *saved =
          builder.CreateLoad(i64Type, savedPointer, "saved.canary");
      builder.CreateStore(saved, sink);
    }
    builder.CreateRetVoid();
    return function;
  };
  llvm::Function *orphan = build("orphan_canary_prologue", false);
  llvm::Function *kept = build("kept_canary_prologue", true);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  orphan = module.getFunction("orphan_canary_prologue");
  kept = module.getFunction("kept_canary_prologue");
  bool ok = expect(orphan != nullptr && kept != nullptr,
                   "orphan canary prologue functions are missing");
  if (orphan != nullptr) {
    ok &= expect(!hasRegisterLoad(*orphan, "FS_OFFSET"),
                 "orphan prologue canary kept its TLS load");
  }
  if (kept != nullptr) {
    ok &= expect(hasRegisterLoad(*kept, "FS_OFFSET"),
                 "live-read canary slot lost its TLS load");
  }
  return ok &&
         verifyOk(module, "module failed verifier after orphan canary test");
}

// 负例（M1）：AS0 canary store 仍可被跨地址空间派生表达式读取，或以
// addrspacecast(slot, AS1) 传给外部调用。反向保护点遇到跨 AS 派生必须
// 保守判为重叠/逃逸并保留 canary store，即使函数带 raw_sp 相位标记。
llvm::MDNode *makeCanaryCheckRemovedRawSpMetadata(llvm::LLVMContext &context);

bool testOrphanCanaryCrossAddressSpaceUseKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-orphan-canary-cross-as", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *ptrAs1Type = llvm::PointerType::get(context, 1);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "orphan_canary_cross_as_sink");
  llvm::Function *as1Consumer = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrAs1Type},
                              false),
      llvm::GlobalValue::ExternalLinkage, "orphan_canary_as1_consumer",
      module);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  struct CrossAsCase {
    llvm::Function *Function = nullptr;
    llvm::WeakTrackingVH Store;
    llvm::WeakTrackingVH LiveLoad;
  };
  auto build = [&](llvm::StringRef name, int mode) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    llvm::Value *tlsBase =
        loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
    llvm::Value *canaryAddress =
        builder.CreateAdd(tlsBase, llvm::ConstantInt::get(i64Type, 40),
                          "tls.canary.addr");
    llvm::Value *canaryPointer =
        builder.CreateIntToPtr(canaryAddress, ptrType, "tls.canary.ptr");
    llvm::LoadInst *canary =
        builder.CreateLoad(i64Type, canaryPointer, "tls.canary");
    llvm::Value *slot = builder.CreateConstGEP1_64(i8Type, frame, 24,
                                                   "saved.canary.ptr");
    llvm::StoreInst *canaryStore = builder.CreateStore(canary, slot);
    llvm::Value *as1Slot = builder.CreateAddrSpaceCast(
        slot, ptrAs1Type, "saved.canary.as1");
    llvm::LoadInst *liveLoad = nullptr;
    if (mode == 1) {
      builder.CreateCall(as1Consumer, {as1Slot});
    } else if (mode == 2) {
      llvm::Value *frozenSlot =
          builder.CreateFreeze(as1Slot, "saved.canary.as1.freeze");
      builder.CreateCall(as1Consumer, {frozenSlot});
    } else {
      llvm::Value *as1Integer = builder.CreatePtrToInt(
          as1Slot, i64Type, "saved.canary.as1.int");
      llvm::Value *roundTrip = builder.CreateIntToPtr(
          as1Integer, ptrType, "saved.canary.roundtrip");
      liveLoad = builder.CreateLoad(
          i64Type, roundTrip, "saved.canary.cross.as.load");
      builder.CreateStore(liveLoad, sink);
    }
    builder.CreateRetVoid();
    function->setMetadata("notdec.canary.check_removed",
                          makeCanaryCheckRemovedRawSpMetadata(context));
    return CrossAsCase{function, llvm::WeakTrackingVH(canaryStore),
                       llvm::WeakTrackingVH(liveLoad)};
  };
  CrossAsCase loadCase = build("orphan_canary_cross_as_load", 0);
  CrossAsCase callCase = build("orphan_canary_cross_as_call", 1);
  CrossAsCase freezeCallCase =
      build("orphan_canary_cross_as_freeze_call", 2);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.OrphanStoresRemoved == 0,
                   "cross-AS orphan canary use reported store removal");
  for (CrossAsCase *testCase : {&loadCase, &callCase, &freezeCallCase}) {
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(testCase->Store) != nullptr,
        "cross-AS orphan canary use erased the canary store");
    ok &= expect(
        testCase->Function != nullptr &&
            hasRegisterLoad(*testCase->Function, "FS_OFFSET"),
        "cross-AS orphan canary use lost the FS_OFFSET load");
  }
  ok &= expect(
      loadCase.Function != nullptr &&
          llvm::dyn_cast_or_null<llvm::LoadInst>(loadCase.LiveLoad) != nullptr,
      "cross-AS orphan canary load was removed");
  ok &= expect(
      callCase.Function != nullptr &&
          hasCallTo(*callCase.Function, "orphan_canary_as1_consumer"),
      "cross-AS orphan canary escape call was removed");
  ok &= expect(
      freezeCallCase.Function != nullptr &&
          hasCallTo(*freezeCallCase.Function, "orphan_canary_as1_consumer"),
      "freeze(addrspacecast) orphan canary escape call was removed");
  return ok && verifyOk(
                   module,
                   "module failed verifier after cross-AS orphan canary test");
}

// FUN_32f150 形态：ptrtoint(gep %notdec_stack.native, 64) 作为 i64 实参传出，
// 只暴露帧内 +64 的整型地址，不覆盖 +120/+136 的孤儿 canary 槽。安全判断必
// 须使用精确帧偏移，不能退化成“只要来自该 alloca 就算逃逸”。
bool testPtrToIntFrameOffsetDoesNotBlockOrphanCanaryCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-orphan-canary-ptrtoint", context);
  attachTestAbi(module);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "ptrtoint_frame_sink");
  auto *consumerType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::Function *consumer = llvm::Function::Create(
      consumerType, llvm::GlobalValue::ExternalLinkage,
      "ptrtoint_frame_consumer", module);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});

  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "ptrtoint_orphan_canary",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 192), nullptr, "notdec_stack.native");

  llvm::Value *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
  llvm::Value *canaryAddress = builder.CreateAdd(
      tlsBase, llvm::ConstantInt::get(i64Type, 40), "tls.canary.addr");
  llvm::Value *canaryPointer =
      builder.CreateIntToPtr(canaryAddress, ptrType, "tls.canary.ptr");
  llvm::LoadInst *canary =
      builder.CreateLoad(i64Type, canaryPointer, "tls.canary");
  llvm::Value *slot120 =
      builder.CreateConstGEP1_64(i8Type, frame, 120, "slot120.ptr");
  llvm::Value *slot136 =
      builder.CreateConstGEP1_64(i8Type, frame, 136, "slot136.ptr");
  llvm::StoreInst *store120 = builder.CreateStore(canary, slot120);
  llvm::StoreInst *store136 = builder.CreateStore(canary, slot136);

  // 与 canary 槽不重叠的活跃帧访问：清理后必须保留。
  llvm::Value *liveSlot =
      builder.CreateConstGEP1_64(i8Type, frame, 16, "live.ptr");
  llvm::StoreInst *liveStore = builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 7), liveSlot);
  llvm::LoadInst *liveLoad = builder.CreateLoad(i64Type, liveSlot, "live.value");
  builder.CreateStore(liveLoad, sink);

  // 帧内 +64 的整型地址作为 i64 实参传给外部调用。
  llvm::Value *argPointer =
      builder.CreateConstGEP1_64(i8Type, frame, 64, "arg.ptr");
  llvm::Value *argInteger =
      builder.CreatePtrToInt(argPointer, i64Type, "arg.int");
  builder.CreateCall(consumerType, consumer, {argInteger});
  builder.CreateRetVoid();

  llvm::WeakTrackingVH store120Handle(store120);
  llvm::WeakTrackingVH store136Handle(store136);
  llvm::WeakTrackingVH liveStoreHandle(liveStore);
  llvm::WeakTrackingVH liveLoadHandle(liveLoad);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("ptrtoint_orphan_canary");
  bool ok = expect(function != nullptr,
                   "ptrtoint orphan canary function is missing");
  if (function != nullptr) {
    ok &= expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                 "ptrtoint non-overlapping arg blocked orphan canary cleanup");
    ok &= expect(hasCallTo(*function, "ptrtoint_frame_consumer"),
                 "ptrtoint frame consumer call was removed");
  }
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(store120Handle) ==
                   nullptr,
               "ptrtoint non-overlapping arg kept the +120 canary store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(store136Handle) ==
                   nullptr,
               "ptrtoint non-overlapping arg kept the +136 canary store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(liveStoreHandle) !=
                   nullptr,
               "orphan canary cleanup removed a live frame store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(liveLoadHandle) !=
                   nullptr,
               "orphan canary cleanup removed a live frame load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after ptrtoint orphan canary test");
}

// GCC shrink-wrapping can emit several canary-protected prologues whose
// epilogues reload @RBP into different SSA values. The prologue store and the
// epilogue load still describe the same frame slot; pairing them is only valid
// while @RBP is not rewritten in between.
bool testStackCanarySavedStoreMatchesAcrossFramePointerLoads() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-frame-pointer-pairing", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::FunctionType *voidFunctionType =
      llvm::FunctionType::get(voidType, {}, false);
  llvm::Function *failFunction = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "__stack_chk_fail", module);

  auto loadTlsCanary = [&](llvm::IRBuilder<> &builder) {
    llvm::LoadInst *base =
        loadRegister(builder, fsOffset, "FS_OFFSET", "fs.base");
    llvm::Value *address = builder.CreateAdd(
        base, llvm::ConstantInt::get(i64Type, 40), "fs.canary.address");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "fs.canary.pointer");
    return builder.CreateLoad(i64Type, pointer, "fs.canary");
  };
  auto frameSlotPointer = [&](llvm::IRBuilder<> &builder, llvm::Value *base,
                              int64_t offset, const std::string &name) {
    llvm::Value *address = builder.CreateAdd(
        base, llvm::ConstantInt::get(i64Type, offset), name + ".addr");
    return builder.CreateIntToPtr(address, ptrType, name + ".ptr");
  };

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i1Type}, false),
      llvm::GlobalValue::ExternalLinkage, "dual_rbp_canary", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *firstPath =
      llvm::BasicBlock::Create(context, "first_path", function);
  llvm::BasicBlock *secondPath =
      llvm::BasicBlock::Create(context, "second_path", function);
  llvm::BasicBlock *firstCheck =
      llvm::BasicBlock::Create(context, "first_check", function);
  llvm::BasicBlock *secondCheck =
      llvm::BasicBlock::Create(context, "second_check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *fail =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(function->getArg(0), firstPath, secondPath);

  builder.SetInsertPoint(firstPath);
  llvm::LoadInst *firstRbpSave =
      loadRegister(builder, rbp, "RBP", "rbp.first.save");
  llvm::LoadInst *firstCanarySave = loadTlsCanary(builder);
  llvm::StoreInst *firstSave = builder.CreateStore(
      firstCanarySave,
      frameSlotPointer(builder, firstRbpSave, -40, "first.saved"));
  builder.CreateBr(firstCheck);

  builder.SetInsertPoint(secondPath);
  llvm::LoadInst *secondRbpSave =
      loadRegister(builder, rbp, "RBP", "rbp.second.save");
  llvm::LoadInst *secondCanarySave = loadTlsCanary(builder);
  llvm::StoreInst *secondSave = builder.CreateStore(
      secondCanarySave,
      frameSlotPointer(builder, secondRbpSave, -56, "second.saved"));
  builder.CreateBr(secondCheck);

  builder.SetInsertPoint(firstCheck);
  llvm::LoadInst *firstRbpCheck =
      loadRegister(builder, rbp, "RBP", "rbp.first.check");
  llvm::LoadInst *firstSaved = builder.CreateLoad(
      i64Type,
      frameSlotPointer(builder, firstRbpCheck, -40, "first.saved.load"),
      "first.saved.value");
  llvm::LoadInst *firstTls = loadTlsCanary(builder);
  llvm::Value *firstSame =
      builder.CreateICmpEQ(firstSaved, firstTls, "first.same");
  builder.CreateCondBr(firstSame, success, fail);

  builder.SetInsertPoint(secondCheck);
  llvm::LoadInst *secondRbpCheck =
      loadRegister(builder, rbp, "RBP", "rbp.second.check");
  llvm::LoadInst *secondSaved = builder.CreateLoad(
      i64Type,
      frameSlotPointer(builder, secondRbpCheck, -56, "second.saved.load"),
      "second.saved.value");
  llvm::LoadInst *secondTls = loadTlsCanary(builder);
  llvm::Value *secondSame =
      builder.CreateICmpEQ(secondSaved, secondTls, "second.same");
  builder.CreateCondBr(secondSame, success, fail);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(fail);
  builder.CreateCall(voidFunctionType, failFunction, {});
  builder.CreateUnreachable();

  llvm::Function *modified = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "dual_rbp_canary_modified", module);
  llvm::BasicBlock *modifiedEntry =
      llvm::BasicBlock::Create(context, "entry", modified);
  llvm::BasicBlock *modifiedPrologue =
      llvm::BasicBlock::Create(context, "prologue", modified);
  llvm::BasicBlock *modifiedRegister =
      llvm::BasicBlock::Create(context, "modify_rbp", modified);
  llvm::BasicBlock *modifiedCheck =
      llvm::BasicBlock::Create(context, "check", modified);
  llvm::BasicBlock *modifiedSuccess =
      llvm::BasicBlock::Create(context, "success", modified);
  llvm::BasicBlock *modifiedFail =
      llvm::BasicBlock::Create(context, "fail", modified);

  builder.SetInsertPoint(modifiedEntry);
  builder.CreateBr(modifiedPrologue);
  builder.SetInsertPoint(modifiedPrologue);
  llvm::LoadInst *modifiedRbpSave =
      loadRegister(builder, rbp, "RBP", "rbp.modified.save");
  llvm::LoadInst *modifiedCanarySave = loadTlsCanary(builder);
  llvm::StoreInst *modifiedSave = builder.CreateStore(
      modifiedCanarySave,
      frameSlotPointer(builder, modifiedRbpSave, -40, "modified.saved"));
  builder.CreateBr(modifiedRegister);
  builder.SetInsertPoint(modifiedRegister);
  storeRegister(builder, rbp, llvm::ConstantInt::get(i64Type, 0x1234), "RBP");
  builder.CreateBr(modifiedCheck);
  builder.SetInsertPoint(modifiedCheck);
  llvm::LoadInst *modifiedRbpCheck =
      loadRegister(builder, rbp, "RBP", "rbp.modified.check");
  llvm::LoadInst *modifiedSaved = builder.CreateLoad(
      i64Type,
      frameSlotPointer(builder, modifiedRbpCheck, -40, "modified.saved.load"),
      "modified.saved.value");
  llvm::LoadInst *modifiedTls = loadTlsCanary(builder);
  llvm::Value *modifiedSame =
      builder.CreateICmpEQ(modifiedSaved, modifiedTls, "modified.same");
  builder.CreateCondBr(modifiedSame, modifiedSuccess, modifiedFail);
  builder.SetInsertPoint(modifiedSuccess);
  builder.CreateRetVoid();
  builder.SetInsertPoint(modifiedFail);
  builder.CreateCall(voidFunctionType, failFunction, {});
  builder.CreateUnreachable();

  llvm::WeakTrackingVH firstSaveHandle(firstSave);
  llvm::WeakTrackingVH secondSaveHandle(secondSave);
  llvm::WeakTrackingVH modifiedSaveHandle(modifiedSave);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("dual_rbp_canary");
  modified = module.getFunction("dual_rbp_canary_modified");
  bool ok = expect(function != nullptr && modified != nullptr,
                   "frame-pointer canary functions are missing");
  ok &= expect(summary.CanaryChecksRemoved == 3,
               "frame-pointer canary checks were not all removed");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(firstSaveHandle) ==
                   nullptr,
               "cross-load RBP-40 canary save was kept");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(secondSaveHandle) ==
                   nullptr,
               "cross-load RBP-56 canary save was kept");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(modifiedSaveHandle) !=
                   nullptr,
               "canary save was paired across an intervening RBP write");
  if (function != nullptr) {
    ok &= expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                 "paired canary saves kept an FS_OFFSET load");
    ok &= expect(!hasCallTo(*function, "__stack_chk_fail"),
                 "paired canary saves kept the fail call");
  }
  if (modified != nullptr) {
    ok &= expect(hasRegisterLoad(*modified, "FS_OFFSET"),
                 "conservatively kept canary save lost its FS_OFFSET load");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after frame-pointer canary pairing");
}

// Local range SSA reassembles a 64-bit frame address from 32-bit halves before
// passing it to an external call. That reassembly is lossless, so the exact
// non-overlapping frame offset must not make an orphan canary slot look
// escaped; a reassembled address that does overlap the slot stays conservative.
bool testBitReassembledFrameAddressKeepsOrphanCanaryCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-bit-reassembly", context);
  attachTestAbi(module);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::FunctionType *voidFunctionType =
      llvm::FunctionType::get(voidType, {}, false);
  llvm::FunctionType *consumerType =
      llvm::FunctionType::get(voidType, {i64Type}, false);
  llvm::Function *consumer = llvm::Function::Create(
      consumerType, llvm::GlobalValue::ExternalLinkage,
      "reassembled_frame_consumer", module);

  auto buildReassembly = [&](llvm::IRBuilder<> &builder,
                             llvm::Value *source, bool highFirst) {
    llvm::Value *low = builder.CreateTrunc(source, i32Type, "low32");
    low = builder.CreateZExt(low, i64Type, "low64");
    llvm::Value *high = builder.CreateLShr(
        source, llvm::ConstantInt::get(i64Type, 32), "high.shift");
    high = builder.CreateTrunc(high, i32Type, "high32");
    high = builder.CreateZExt(high, i64Type, "high64");
    high = builder.CreateShl(high, llvm::ConstantInt::get(i64Type, 32),
                             "high.assembled");
    return highFirst ? builder.CreateOr(high, low, "frame.reassembled")
                     : builder.CreateOr(low, high, "frame.reassembled");
  };

  auto buildOrphan = [&](llvm::StringRef name, int64_t escapingOffset,
                         bool highFirst) {
    llvm::Function *function = llvm::Function::Create(
        voidFunctionType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 192), nullptr, "notdec_stack.native");
    llvm::LoadInst *tlsBase =
        loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
    llvm::Value *canaryAddress = builder.CreateAdd(
        tlsBase, llvm::ConstantInt::get(i64Type, 40), "tls.canary.addr");
    llvm::Value *canaryPointer =
        builder.CreateIntToPtr(canaryAddress, ptrType, "tls.canary.ptr");
    llvm::LoadInst *canary =
        builder.CreateLoad(i64Type, canaryPointer, "tls.canary");
    llvm::Value *slot =
        builder.CreateConstGEP1_64(i8Type, frame, 136, "slot136.ptr");
    llvm::StoreInst *store = builder.CreateStore(canary, slot);
    llvm::Value *argumentPointer = builder.CreateConstGEP1_64(
        i8Type, frame, escapingOffset, "escaping.ptr");
    llvm::Value *argument =
        builder.CreatePtrToInt(argumentPointer, i64Type, "escaping.int");
    llvm::Value *reassembled = buildReassembly(builder, argument, highFirst);
    builder.CreateCall(consumerType, consumer, {reassembled});
    builder.CreateRetVoid();
    return store;
  };

  llvm::StoreInst *positiveStore =
      buildOrphan("reassembled_64_orphan_canary", 64, false);
  llvm::StoreInst *negativeStore =
      buildOrphan("reassembled_136_orphan_canary", 136, true);
  llvm::WeakTrackingVH positiveStoreHandle(positiveStore);
  llvm::WeakTrackingVH negativeStoreHandle(negativeStore);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *positive =
      module.getFunction("reassembled_64_orphan_canary");
  llvm::Function *negative =
      module.getFunction("reassembled_136_orphan_canary");
  bool ok = expect(positive != nullptr && negative != nullptr,
                   "bit-reassembled canary functions are missing");
  if (positive != nullptr) {
    ok &= expect(!hasRegisterLoad(*positive, "FS_OFFSET"),
                 "non-overlapping reassembled frame address kept the orphan "
                 "canary store");
    ok &= expect(hasCallTo(*positive, "reassembled_frame_consumer"),
                 "non-overlapping reassembled frame call was removed");
  }
  if (negative != nullptr) {
    ok &= expect(hasRegisterLoad(*negative, "FS_OFFSET"),
                 "overlapping reassembled frame address lost its TLS load");
    ok &= expect(hasCallTo(*negative, "reassembled_frame_consumer"),
                 "overlapping reassembled frame call was removed");
  }
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(positiveStoreHandle) ==
                   nullptr,
               "non-overlapping reassembled frame address kept the canary "
               "store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(negativeStoreHandle) !=
                   nullptr,
               "overlapping reassembled frame address erased the canary "
               "store");
  return ok && verifyOk(
                   module,
                   "module failed verifier after bit reassembly canary test");
}

// Lifted x64 addresses the same saved canary slot through independent
// `load @RSP` instructions in the prologue and the epilogue. Pairing them is
// sound while @RSP is not rewritten in between; an ordinary call is harmless
// because the ABI restores RSP on return.
bool testStackCanarySavedStoreMatchesAcrossStackPointerLoads() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-stack-pointer-pairing", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::FunctionType *voidFunctionType =
      llvm::FunctionType::get(voidType, {}, false);
  llvm::Function *failFunction = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "__stack_chk_fail", module);
  llvm::Function *ordinaryCall = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "rsp_pairing_callee", module);

  auto loadTlsCanary = [&](llvm::IRBuilder<> &builder) {
    llvm::LoadInst *base =
        loadRegister(builder, fsOffset, "FS_OFFSET", "fs.base");
    llvm::Value *address = builder.CreateAdd(
        base, llvm::ConstantInt::get(i64Type, 40), "fs.canary.address");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "fs.canary.pointer");
    return builder.CreateLoad(i64Type, pointer, "fs.canary");
  };
  auto frameSlotPointer = [&](llvm::IRBuilder<> &builder, llvm::Value *base,
                              int64_t offset, const std::string &name) {
    llvm::Value *address = builder.CreateAdd(
        base, llvm::ConstantInt::get(i64Type, offset), name + ".addr");
    return builder.CreateIntToPtr(address, ptrType, name + ".ptr");
  };

  llvm::Function *function = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "rsp_canary_pairing", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *fail =
      llvm::BasicBlock::Create(context, "fail", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *saveBase =
      loadRegister(builder, rsp, "RSP", "rsp.prologue");
  llvm::LoadInst *saveCanary = loadTlsCanary(builder);
  llvm::StoreInst *save = builder.CreateStore(
      saveCanary,
      frameSlotPointer(builder, saveBase, 17368, "rsp.saved"));
  builder.CreateCall(voidFunctionType, ordinaryCall, {});
  llvm::LoadInst *checkBase =
      loadRegister(builder, rsp, "RSP", "rsp.epilogue");
  llvm::LoadInst *saved = builder.CreateLoad(
      i64Type,
      frameSlotPointer(builder, checkBase, 17368, "rsp.saved.load"),
      "rsp.saved.value");
  llvm::LoadInst *tls = loadTlsCanary(builder);
  llvm::Value *same = builder.CreateICmpEQ(saved, tls, "rsp.canary.same");
  builder.CreateCondBr(same, success, fail);
  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(fail);
  builder.CreateCall(voidFunctionType, failFunction, {});
  builder.CreateUnreachable();

  llvm::Function *modified = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i1Type}, false),
      llvm::GlobalValue::ExternalLinkage, "rsp_canary_pairing_modified",
      module);
  llvm::BasicBlock *modifiedEntry =
      llvm::BasicBlock::Create(context, "entry", modified);
  llvm::BasicBlock *clean =
      llvm::BasicBlock::Create(context, "clean", modified);
  llvm::BasicBlock *writeRsp =
      llvm::BasicBlock::Create(context, "write_rsp", modified);
  llvm::BasicBlock *modifiedCheck =
      llvm::BasicBlock::Create(context, "check", modified);
  llvm::BasicBlock *modifiedSuccess =
      llvm::BasicBlock::Create(context, "success", modified);
  llvm::BasicBlock *modifiedFail =
      llvm::BasicBlock::Create(context, "fail", modified);
  builder.SetInsertPoint(modifiedEntry);
  llvm::LoadInst *modifiedSaveBase =
      loadRegister(builder, rsp, "RSP", "rsp.modified.prologue");
  llvm::LoadInst *modifiedSaveCanary = loadTlsCanary(builder);
  llvm::StoreInst *modifiedSave = builder.CreateStore(
      modifiedSaveCanary,
      frameSlotPointer(builder, modifiedSaveBase, 17368, "rsp.modified.saved"));
  builder.CreateCondBr(modified->getArg(0), clean, writeRsp);
  builder.SetInsertPoint(writeRsp);
  storeRegister(builder, rsp, llvm::ConstantInt::get(i64Type, 0x1234), "RSP");
  builder.CreateBr(modifiedCheck);
  builder.SetInsertPoint(clean);
  builder.CreateBr(modifiedCheck);
  builder.SetInsertPoint(modifiedCheck);
  llvm::LoadInst *modifiedCheckBase =
      loadRegister(builder, rsp, "RSP", "rsp.modified.epilogue");
  llvm::LoadInst *modifiedSaved = builder.CreateLoad(
      i64Type,
      frameSlotPointer(builder, modifiedCheckBase, 17368,
                       "rsp.modified.saved.load"),
      "rsp.modified.saved.value");
  llvm::LoadInst *modifiedTls = loadTlsCanary(builder);
  llvm::Value *modifiedSame =
      builder.CreateICmpEQ(modifiedSaved, modifiedTls, "rsp.modified.same");
  builder.CreateCondBr(modifiedSame, modifiedSuccess, modifiedFail);
  builder.SetInsertPoint(modifiedSuccess);
  builder.CreateRetVoid();
  builder.SetInsertPoint(modifiedFail);
  builder.CreateCall(voidFunctionType, failFunction, {});
  builder.CreateUnreachable();

  llvm::WeakTrackingVH saveHandle(save);
  llvm::WeakTrackingVH modifiedSaveHandle(modifiedSave);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("rsp_canary_pairing");
  modified = module.getFunction("rsp_canary_pairing_modified");
  bool ok = expect(function != nullptr && modified != nullptr,
                   "stack-pointer canary functions are missing");
  ok &= expect(summary.CanaryChecksRemoved >= 1,
               "stack-pointer canary check was not removed");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(saveHandle) == nullptr,
               "cross-load RSP+17368 canary save was kept");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(modifiedSaveHandle) != nullptr,
      "canary save was paired across an intervening RSP write");
  if (function != nullptr) {
    ok &= expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                 "paired stack-pointer canary save kept an FS_OFFSET load");
    ok &= expect(!hasCallTo(*function, "__stack_chk_fail"),
                 "paired stack-pointer canary save kept the fail call");
    ok &= expect(hasCallTo(*function, "rsp_pairing_callee"),
                 "ordinary call between paired RSP loads was removed");
  }
  if (modified != nullptr) {
    ok &= expect(hasRegisterLoad(*modified, "FS_OFFSET"),
                 "conservatively kept stack-pointer save lost its FS_OFFSET "
                 "load");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after stack-pointer canary pairing");
}

// GCC discards the live x87 value with `fstp %st(0)` before entering
// __stack_chk_fail when the protected function returns long double. The lifted
// fail block therefore contains a `notdec.x87.pop` call and stores to @ST0/@ST1
// that are setup, not arbitrary fail-side effects.
bool testStackCanaryFailBlockWithX87PopIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-x87-pop-fail", context);
  attachTestAbi(module);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *x87Type = llvm::Type::getX86_FP80Ty(context);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", x87Type, 0, 10);
  llvm::GlobalVariable *st1 =
      createRegisterGlobal(module, "ST1", x87Type, 16, 10);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::FunctionType *voidFunctionType =
      llvm::FunctionType::get(voidType, {}, false);
  llvm::Function *failFunction = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "__stack_chk_fail", module);
  llvm::Function *popFunction = llvm::Function::Create(
      llvm::FunctionType::get(x87Type, {}, false),
      llvm::GlobalValue::ExternalLinkage, "notdec.x87.pop", module);
  llvm::Function *sideEffectFunction = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "x87_fail_side_effect", module);
  llvm::GlobalVariable *unrelatedGlobal = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unrelated_fail_global");

  auto loadTlsCanary = [&](llvm::IRBuilder<> &builder) {
    llvm::LoadInst *base =
        loadRegister(builder, fsOffset, "FS_OFFSET", "fs.base");
    llvm::Value *address = builder.CreateAdd(
        base, llvm::ConstantInt::get(i64Type, 40), "fs.canary.address");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "fs.canary.pointer");
    return builder.CreateLoad(i64Type, pointer, "fs.canary");
  };
  struct CheckedFunction {
    llvm::Function *Function;
    llvm::BasicBlock *Fail;
  };
  auto buildCheckedFunction = [&](llvm::StringRef name) {
    llvm::Function *function = llvm::Function::Create(
        voidFunctionType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *success =
        llvm::BasicBlock::Create(context, "success", function);
    llvm::BasicBlock *fail =
        llvm::BasicBlock::Create(context, "fail", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    llvm::Value *slot =
        builder.CreateConstGEP1_64(i8Type, frame, 24, "saved.canary.ptr");
    llvm::LoadInst *saveCanary = loadTlsCanary(builder);
    builder.CreateStore(saveCanary, slot);
    llvm::LoadInst *saved =
        builder.CreateLoad(i64Type, slot, "saved.canary");
    llvm::LoadInst *tls = loadTlsCanary(builder);
    llvm::Value *same = builder.CreateICmpEQ(saved, tls, "canary.same");
    builder.CreateCondBr(same, success, fail);
    builder.SetInsertPoint(success);
    builder.CreateRetVoid();
    builder.SetInsertPoint(fail);
    return CheckedFunction{function, fail};
  };

  CheckedFunction early = buildCheckedFunction("x87_early_canary");
  {
    llvm::IRBuilder<> builder(early.Fail);
    llvm::LoadInst *st1Value = builder.CreateLoad(x87Type, st1, "st1.value");
    builder.CreateStore(st1Value, st0);
    llvm::CallInst *pop = builder.CreateCall(
        popFunction->getFunctionType(), popFunction, {});
    builder.CreateStore(pop, st1);
    builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
    builder.CreateUnreachable();
  }

  CheckedFunction late = buildCheckedFunction("x87_late_canary");
  {
    llvm::IRBuilder<> builder(late.Fail);
    builder.CreateCall(popFunction->getFunctionType(), popFunction, {});
    builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
    builder.CreateUnreachable();
  }

  CheckedFunction globalStore =
      buildCheckedFunction("x87_global_store_canary");
  {
    llvm::IRBuilder<> builder(globalStore.Fail);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), unrelatedGlobal);
    builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
    builder.CreateUnreachable();
  }

  CheckedFunction sideEffect = buildCheckedFunction("x87_side_effect_canary");
  {
    llvm::IRBuilder<> builder(sideEffect.Fail);
    builder.CreateCall(sideEffectFunction->getFunctionType(),
                       sideEffectFunction, {});
    builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
    builder.CreateUnreachable();
  }

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *earlyFunction = module.getFunction("x87_early_canary");
  llvm::Function *lateFunction = module.getFunction("x87_late_canary");
  llvm::Function *globalStoreFunction =
      module.getFunction("x87_global_store_canary");
  llvm::Function *sideEffectFunctionAfter =
      module.getFunction("x87_side_effect_canary");
  bool ok = expect(earlyFunction != nullptr && lateFunction != nullptr &&
                       globalStoreFunction != nullptr &&
                       sideEffectFunctionAfter != nullptr,
                   "x87 canary functions are missing");
  ok &= expect(summary.CanaryChecksRemoved == 2,
               "x87 pop fail setup was not recognized exactly twice");
  if (earlyFunction != nullptr) {
    ok &= expect(!hasCallTo(*earlyFunction, "__stack_chk_fail"),
                 "early x87 canary fail call was kept");
    ok &= expect(!hasCallTo(*earlyFunction, "notdec.x87.pop"),
                 "early x87 canary discard call was kept");
    ok &= expect(!hasRegisterLoad(*earlyFunction, "FS_OFFSET"),
                 "early x87 canary fail block kept the FS_OFFSET load");
  }
  if (lateFunction != nullptr) {
    ok &= expect(!hasCallTo(*lateFunction, "__stack_chk_fail"),
                 "late x87 canary fail call was kept");
    ok &= expect(!hasCallTo(*lateFunction, "notdec.x87.pop"),
                 "late x87 canary discard call was kept");
    ok &= expect(!hasRegisterLoad(*lateFunction, "FS_OFFSET"),
                 "late x87 canary fail block kept the FS_OFFSET load");
  }
  if (globalStoreFunction != nullptr) {
    ok &= expect(hasCallTo(*globalStoreFunction, "__stack_chk_fail"),
                 "x87 canary fail block with an unrelated global store was "
                 "removed");
    ok &= expect(hasRegisterLoad(*globalStoreFunction, "FS_OFFSET"),
                 "x87 canary fail block with an unrelated global store lost "
                 "its FS_OFFSET load");
  }
  if (sideEffectFunctionAfter != nullptr) {
    ok &= expect(hasCallTo(*sideEffectFunctionAfter, "__stack_chk_fail"),
                 "x87 canary fail block with a side-effecting call was "
                 "removed");
    ok &= expect(hasRegisterLoad(*sideEffectFunctionAfter, "FS_OFFSET"),
                 "x87 canary fail block with a side-effecting call lost its "
                 "FS_OFFSET load");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after x87 canary fail block test");
}

// An active load through a PHI pointer that only selects non-overlapping frame
// slots (or a global) is not a reader of the orphan canary slot. A PHI with an
// overlapping incoming value or a dynamic loop-carried frame address stays
// conservative.
bool testPhiLoadOfNonOverlappingFrameSlotAllowsOrphanCanaryCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-phi-frame-slot", context);
  attachTestAbi(module);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *otherGlobal = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "other_global");
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);

  auto loadTlsCanary = [&](llvm::IRBuilder<> &builder) {
    llvm::LoadInst *base =
        loadRegister(builder, fsOffset, "FS_OFFSET", "fs.base");
    llvm::Value *address = builder.CreateAdd(
        base, llvm::ConstantInt::get(i64Type, 40), "fs.canary.address");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "fs.canary.pointer");
    return builder.CreateLoad(i64Type, pointer, "fs.canary");
  };
  struct OrphanFunction {
    llvm::Function *Function;
    llvm::StoreInst *Store;
  };
  auto buildOrphan = [&](llvm::StringRef name, int64_t firstOffset,
                         bool dynamicBackedge) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(i64Type, {i1Type, i64Type}, false),
        llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 384), nullptr, "notdec_stack.native");
    llvm::LoadInst *canary = loadTlsCanary(builder);
    llvm::Value *slot =
        builder.CreateConstGEP1_64(i8Type, frame, 280, "slot280.ptr");
    llvm::StoreInst *store = builder.CreateStore(canary, slot);
    llvm::Value *incoming = builder.CreateConstGEP1_64(
        i8Type, frame, firstOffset, "incoming.ptr");

    if (!dynamicBackedge) {
      llvm::BasicBlock *first =
          llvm::BasicBlock::Create(context, "b1", function);
      llvm::BasicBlock *second =
          llvm::BasicBlock::Create(context, "b2", function);
      llvm::BasicBlock *join =
          llvm::BasicBlock::Create(context, "join", function);
      builder.CreateCondBr(function->getArg(0), first, second);
      builder.SetInsertPoint(first);
      builder.CreateBr(join);
      builder.SetInsertPoint(second);
      builder.CreateBr(join);
      builder.SetInsertPoint(join);
      llvm::PHINode *phi =
          builder.CreatePHI(ptrType, 2, "loaded.pointer");
      phi->addIncoming(incoming, first);
      phi->addIncoming(otherGlobal, second);
      llvm::LoadInst *loaded =
          builder.CreateLoad(i64Type, phi, "nonoverlapping.load");
      builder.CreateRet(loaded);
    } else {
      llvm::BasicBlock *loop =
          llvm::BasicBlock::Create(context, "loop", function);
      llvm::BasicBlock *exit =
          llvm::BasicBlock::Create(context, "exit", function);
      builder.CreateBr(loop);
      builder.SetInsertPoint(loop);
      llvm::PHINode *phi =
          builder.CreatePHI(ptrType, 2, "loaded.pointer");
      phi->addIncoming(incoming, entry);
      llvm::Value *dynamic =
          builder.CreateGEP(i8Type, phi, function->getArg(1), "dynamic.ptr");
      phi->addIncoming(dynamic, loop);
      llvm::LoadInst *loaded =
          builder.CreateLoad(i64Type, phi, "dynamic.load");
      llvm::Value *done = builder.CreateICmpEQ(
          function->getArg(1), llvm::ConstantInt::get(i64Type, 0), "done");
      builder.CreateCondBr(done, exit, loop);
      builder.SetInsertPoint(exit);
      builder.CreateRet(loaded);
    }
    return OrphanFunction{function, store};
  };

  OrphanFunction positive = buildOrphan("phi_nonoverlap_orphan", 224, false);
  OrphanFunction overlapping = buildOrphan("phi_overlap_orphan", 276, false);
  OrphanFunction dynamic = buildOrphan("phi_dynamic_orphan", 224, true);
  llvm::WeakTrackingVH positiveStoreHandle(positive.Store);
  llvm::WeakTrackingVH overlappingStoreHandle(overlapping.Store);
  llvm::WeakTrackingVH dynamicStoreHandle(dynamic.Store);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *positiveFunction = module.getFunction("phi_nonoverlap_orphan");
  llvm::Function *overlappingFunction =
      module.getFunction("phi_overlap_orphan");
  llvm::Function *dynamicFunction = module.getFunction("phi_dynamic_orphan");
  bool ok = expect(positiveFunction != nullptr &&
                       overlappingFunction != nullptr &&
                       dynamicFunction != nullptr,
                   "PHI orphan canary functions are missing");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(positiveStoreHandle) == nullptr,
      "non-overlapping PHI load kept the orphan canary store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(overlappingStoreHandle) !=
                   nullptr,
               "overlapping PHI load erased the orphan canary store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(dynamicStoreHandle) != nullptr,
      "dynamic PHI backedge erased the orphan canary store");
  if (positiveFunction != nullptr) {
    ok &= expect(!hasRegisterLoad(*positiveFunction, "FS_OFFSET"),
                 "non-overlapping PHI load kept the orphan FS_OFFSET load");
  }
  if (overlappingFunction != nullptr) {
    ok &= expect(hasRegisterLoad(*overlappingFunction, "FS_OFFSET"),
                 "overlapping PHI load lost its orphan FS_OFFSET load");
  }
  if (dynamicFunction != nullptr) {
    ok &= expect(hasRegisterLoad(*dynamicFunction, "FS_OFFSET"),
                 "dynamic PHI backedge lost its orphan FS_OFFSET load");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after PHI orphan canary test");
}

// NativeStackAddressAnalysis 必须用 RPO + worklist 复现旧全块迭代的结果：
// 回边两侧一致的状态继续有效，而不一致汇合处的指令必须返回 nullopt。
bool testStackAddressAnalysisHandlesLoopAndConflictingJoin() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-address-rpo", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *type = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i1Type}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "stack_address_rpo_loop",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *body = llvm::BasicBlock::Create(context, "body", function);
  llvm::BasicBlock *join1 =
      llvm::BasicBlock::Create(context, "join1", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *join2 =
      llvm::BasicBlock::Create(context, "join2", function);

  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *entryLoad = builder.CreateLoad(i64Type, rsp, "entry.rsp");
  llvm::Value *entrySp = builder.CreateAdd(
      entryLoad, llvm::ConstantInt::get(i64Type, -32), "entry.sp");
  builder.CreateStore(entrySp, rsp);
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  llvm::LoadInst *headerLoad = builder.CreateLoad(i64Type, rsp, "header.rsp");
  builder.CreateCondBr(function->getArg(0), body, join1);

  builder.SetInsertPoint(body);
  llvm::LoadInst *bodyLoad = builder.CreateLoad(i64Type, rsp, "body.rsp");
  llvm::Value *bodyDown = builder.CreateAdd(
      bodyLoad, llvm::ConstantInt::get(i64Type, -16), "body.down");
  builder.CreateStore(bodyDown, rsp);
  llvm::LoadInst *bodyRestoreLoad =
      builder.CreateLoad(i64Type, rsp, "body.restore.rsp");
  llvm::Value *bodyUp = builder.CreateAdd(
      bodyRestoreLoad, llvm::ConstantInt::get(i64Type, 16), "body.up");
  builder.CreateStore(bodyUp, rsp);
  builder.CreateBr(header);

  builder.SetInsertPoint(join1);
  builder.CreateCondBr(function->getArg(0), left, right);

  builder.SetInsertPoint(left);
  llvm::LoadInst *leftLoad = builder.CreateLoad(i64Type, rsp, "left.rsp");
  llvm::Value *leftSp = builder.CreateAdd(
      leftLoad, llvm::ConstantInt::get(i64Type, -8), "left.sp");
  builder.CreateStore(leftSp, rsp);
  builder.CreateBr(join2);

  builder.SetInsertPoint(right);
  builder.CreateBr(join2);

  builder.SetInsertPoint(join2);
  llvm::LoadInst *joinLoad = builder.CreateLoad(i64Type, rsp, "join.rsp");
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackAddressAnalysis analysis(*function, rsp, "RSP");
  auto offsetBefore = [&](const llvm::Instruction &instruction)
      -> std::optional<int64_t> {
    std::optional<notdec::bin2llvm::NativeStackAddress> address =
        analysis.stackPointerBefore(instruction);
    if (!address) {
      return std::nullopt;
    }
    return address->Offset;
  };
  auto expectOffset = [&](const llvm::Instruction &instruction,
                          std::optional<int64_t> expected,
                          const char *message) {
    return expect(offsetBefore(instruction) == expected, message);
  };

  std::optional<notdec::bin2llvm::NativeStackAddress> entryAddress =
      analysis.stackPointerBefore(*entryLoad);
  bool ok = expect(
      entryAddress.has_value() &&
          entryAddress->Kind ==
              notdec::bin2llvm::NativeStackAddressKind::EntryStackPointer &&
          entryAddress->Base == nullptr && entryAddress->Offset == 0,
      "entry stack pointer state is wrong");
  ok &= expectOffset(*headerLoad, -32,
                     "loop header lost the consistent stack pointer state");
  ok &= expectOffset(*bodyLoad, -32,
                     "loop body entry stack pointer state is wrong");
  ok &= expectOffset(*bodyRestoreLoad, -48,
                     "loop body adjusted stack pointer state is wrong");
  ok &= expectOffset(*leftLoad, -32,
                     "left branch stack pointer state is wrong");
  ok &= expect(offsetBefore(*joinLoad) == std::nullopt,
               "conflicting predecessor stack pointers did not yield nullopt");
  return ok && verifyOk(module,
                        "module failed verifier after stack address RPO test");
}

// 尾声检查后的成功块若有遵循模块 ABI 的外部尾调用，标志写必死；已知非变参
// 原型（free）还 clobber RAX 而不读它。变参（printf 读 AL/RAX）与未知外部
// 调用对 RAX 必须保守保留，序言保存随之保留。
bool testStackCanaryTailCallExternalClobbersFlagsAndScratchRegister() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-tail-call-external", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *cf = createRegisterGlobal(module, "CF", i8Type, 0, 1);
  llvm::GlobalVariable *of = createRegisterGlobal(module, "OF", i8Type, 0, 1);
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);

  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  auto *fflushType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false);
  llvm::Function *fflushUnlocked = llvm::Function::Create(
      fflushType, llvm::GlobalValue::ExternalLinkage, "fflush_unlocked",
      module);
  llvm::Function *freeFunction = llvm::Function::Create(
      fflushType, llvm::GlobalValue::ExternalLinkage, "free", module);
  auto *printfType = llvm::FunctionType::get(
      llvm::Type::getInt32Ty(context), {ptrType}, true);
  llvm::Function *printfFunction = llvm::Function::Create(
      printfType, llvm::GlobalValue::ExternalLinkage, "printf", module);
  llvm::Function *unknownFunction = llvm::Function::Create(
      fflushType, llvm::GlobalValue::ExternalLinkage, "unknown_ext_fn",
      module);

  struct TailCallFixture {
    llvm::Function *Function = nullptr;
    llvm::WeakTrackingVH PrologueSave;
    llvm::WeakTrackingVH DiffStore;
  };
  auto build = [&](llvm::StringRef name, llvm::Function *externalCallee,
                   llvm::FunctionType *externalType, bool overwriteRax) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *check =
        llvm::BasicBlock::Create(context, "check", function);
    llvm::BasicBlock *success =
        llvm::BasicBlock::Create(context, "success", function);
    llvm::BasicBlock *failBlock =
        llvm::BasicBlock::Create(context, "fail", function);

    llvm::IRBuilder<> builder(entry);
    auto *stack = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        i8Type, stack, llvm::ConstantInt::get(i64Type, 24),
        "saved_canary_ptr");
    llvm::LoadInst *prologueBase =
        loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base_save");
    llvm::Value *prologuePointer = builder.CreateIntToPtr(
        builder.CreateAdd(prologueBase, llvm::ConstantInt::get(i64Type, 40),
                          "tls_canary_save_addr"),
        ptrType, "tls_canary_save_ptr");
    llvm::Value *prologueCanary =
        builder.CreateLoad(i64Type, prologuePointer, "tls_canary_save");
    llvm::StoreInst *prologueSave = builder.CreateStore(prologueCanary, slot);
    builder.CreateBr(check);

    builder.SetInsertPoint(check);
    llvm::LoadInst *savedLoad = builder.CreateLoad(i64Type, slot, "saved_canary");
    storeRegister(builder, rax, savedLoad, "RAX");
    auto loadTlsCanary = [&](const char *baseName, const char *addressName,
                             const char *pointerName, const char *canaryName) {
      llvm::LoadInst *base =
          loadRegister(builder, fsOffset, "FS_OFFSET", baseName);
      llvm::Value *pointer = builder.CreateIntToPtr(
          builder.CreateAdd(base, llvm::ConstantInt::get(i64Type, 40),
                            addressName),
          ptrType, pointerName);
      return builder.CreateLoad(i64Type, pointer, canaryName);
    };
    llvm::LoadInst *subCanary =
        loadTlsCanary("fs_base_sub", "tls_sub_addr", "tls_sub_ptr",
                      "tls_canary_sub");
    llvm::LoadInst *cfCanary =
        loadTlsCanary("fs_base_cf", "tls_cf_addr", "tls_cf_ptr",
                      "tls_canary_cf");
    llvm::LoadInst *ofCanary =
        loadTlsCanary("fs_base_of", "tls_of_addr", "tls_of_ptr",
                      "tls_canary_of");
    llvm::Value *diff = builder.CreateSub(savedLoad, subCanary, "canary_sub");
    llvm::StoreInst *diffStore = storeRegister(builder, rax, diff, "RAX");
    llvm::Value *zero64 = llvm::ConstantInt::get(i64Type, 0);
    llvm::Value *one64 = llvm::ConstantInt::get(i64Type, 1);
    llvm::Value *signFlag = builder.CreateSExt(
        builder.CreateICmpSLT(diff, zero64, "sf_compare"), i8Type, "sf_value");
    storeRegister(builder, sf, signFlag, "SF", 1);
    llvm::Value *parityFlag = builder.CreateZExt(
        builder.CreateICmpEQ(builder.CreateAnd(diff, one64, "parity_low"),
                             zero64, "pf_compare"),
        i8Type, "pf_value");
    storeRegister(builder, pf, parityFlag, "PF", 1);
    llvm::Value *zeroFlag = builder.CreateZExt(
        builder.CreateICmpEQ(diff, zero64, "zf_compare"), i8Type, "zf_value");
    storeRegister(builder, zf, zeroFlag, "ZF", 1);
    llvm::Value *carry =
        builder.CreateICmpULT(savedLoad, cfCanary, "cf_compare");
    storeRegister(builder, cf, builder.CreateZExt(carry, i8Type, "cf_value"),
                  "CF", 1);
    llvm::Function *overflowDeclaration =
        llvm::Intrinsic::getOrInsertDeclaration(
            &module, llvm::Intrinsic::ssub_with_overflow, {i64Type});
    llvm::CallInst *overflow = builder.CreateCall(
        overflowDeclaration, {savedLoad, ofCanary}, "of_overflow");
    llvm::Value *overflowBit =
        builder.CreateExtractValue(overflow, 1, "of_bit");
    storeRegister(builder, of,
                  builder.CreateZExt(overflowBit, i8Type, "of_value"), "OF", 1);
    llvm::Value *same =
        builder.CreateICmpEQ(savedLoad, subCanary, "canary_same");
    builder.CreateCondBr(same, success, failBlock);

    builder.SetInsertPoint(success);
    if (overwriteRax) {
      storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 7), "RAX");
    }
    llvm::CallInst *tailCall = builder.CreateCall(
        externalType, externalCallee,
        {llvm::ConstantPointerNull::get(ptrType)});
    tailCall->setTailCallKind(llvm::CallInst::TCK_Tail);
    builder.CreateRetVoid();

    builder.SetInsertPoint(failBlock);
    builder.CreateCall(voidType, failFunction, {});
    builder.CreateUnreachable();

    TailCallFixture fixture;
    fixture.Function = function;
    fixture.PrologueSave = llvm::WeakTrackingVH(prologueSave);
    fixture.DiffStore = llvm::WeakTrackingVH(diffStore);
    return fixture;
  };

  TailCallFixture fflushCase =
      build("tail_fflush_unlocked_case", fflushUnlocked, fflushType, true);
  TailCallFixture freeCase =
      build("tail_free_case", freeFunction, fflushType, false);
  TailCallFixture printfCase =
      build("tail_printf_case", printfFunction, printfType, false);
  TailCallFixture unknownCase =
      build("tail_unknown_case", unknownFunction, fflushType, false);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  auto noFlagStores = [](llvm::Function *function) {
    return !hasRegisterStore(*function, "CF") &&
           !hasRegisterStore(*function, "OF") &&
           !hasRegisterStore(*function, "SF") &&
           !hasRegisterStore(*function, "PF") &&
           !hasRegisterStore(*function, "ZF");
  };
  bool ok = expect(summary.CanaryChecksRemoved == 4,
                   "tail-call external cases did not remove all checks");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fflushCase.PrologueSave) ==
          nullptr,
      "fflush tail-call case kept the prologue canary save");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fflushCase.DiffStore) ==
                   nullptr,
               "fflush tail-call case kept the RAX diff store");
  ok &= expect(!hasRegisterLoad(*fflushCase.Function, "FS_OFFSET"),
               "fflush tail-call case kept an FS_OFFSET load");
  ok &= expect(countStoresTo(*fflushCase.Function, rax) == 1,
               "fflush tail-call case lost the success RAX overwrite");
  ok &= expect(noFlagStores(fflushCase.Function),
               "fflush tail-call case kept a flag store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(freeCase.PrologueSave) == nullptr,
      "free tail-call case kept the prologue canary save");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(freeCase.DiffStore) ==
                   nullptr,
               "free tail-call case kept the RAX diff store");
  ok &= expect(!hasRegisterLoad(*freeCase.Function, "FS_OFFSET"),
               "free tail-call case kept an FS_OFFSET load");
  ok &= expect(countStoresTo(*freeCase.Function, rax) == 0,
               "free tail-call case kept a RAX store");
  ok &= expect(noFlagStores(freeCase.Function),
               "free tail-call case kept a flag store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(printfCase.DiffStore) !=
                   nullptr,
               "printf vararg tail call erased the RAX diff store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(printfCase.PrologueSave) ==
          nullptr,
      "printf vararg tail call kept the prologue canary save");
  ok &= expect(!hasRegisterLoad(*printfCase.Function, "FS_OFFSET"),
               "printf vararg tail call kept its FS_OFFSET load");
  ok &= expect(countStoresTo(*printfCase.Function, rax) == 1,
               "printf vararg tail call changed the RAX stores");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(unknownCase.DiffStore) != nullptr,
      "unknown external tail call erased the RAX diff store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(unknownCase.PrologueSave) ==
          nullptr,
      "unknown external tail call kept the prologue canary save");
  ok &= expect(!hasRegisterLoad(*unknownCase.Function, "FS_OFFSET"),
               "unknown external tail call kept its FS_OFFSET load");
  ok &= expect(countStoresTo(*unknownCase.Function, rax) == 1,
               "unknown external tail call changed the RAX stores");
  return ok && verifyOk(
                   module,
                   "module failed verifier after tail-call external test");
}

// GCC -fstack-protector-strong 在无返回函数入口固定发射
// `mov fs:0x28,%rax; mov %rax,slot; xor %eax,%eax`：动态局部数组使通用孤儿
// 判断保守拒绝时，仅该严格模式可删序言保存与 scratch 写、保留 xor 清零。
bool testGccPrologueZeroedOrphanCanaryCleanedDespiteDynamicLocalArray() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-gcc-orphan-canary", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "gcc_orphan_sink");
  auto *escapeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false);
  llvm::Function *escapeSink = llvm::Function::Create(
      escapeType, llvm::GlobalValue::ExternalLinkage,
      "gcc_orphan_escape_sink", module);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i32Type, 64, 32);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i64Type}, false);

  enum class GccVariant {
    Positive,
    MissingZeroClear,
    NonZeroClear,
    SecondTlsLoad,
    DirectSlotLoad,
    PtrToIntSlot,
  };
  struct GccFixture {
    llvm::Function *Function = nullptr;
    llvm::WeakTrackingVH PrologueSave;
    llvm::WeakTrackingVH ScratchStore;
    llvm::WeakTrackingVH ZeroClearStore;
    llvm::WeakTrackingVH DynamicLoad;
  };
  auto build = [&](llvm::StringRef name, GccVariant variant) {
    llvm::Function *function = llvm::Function::Create(
        functionType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 384), nullptr, "notdec_stack.native");
    auto loadTlsCanary = [&](const char *baseName, const char *addrName,
                             const char *ptrName, const char *canaryName) {
      llvm::LoadInst *base =
          loadRegister(builder, fsOffset, "FS_OFFSET", baseName);
      llvm::Value *pointer = builder.CreateIntToPtr(
          builder.CreateAdd(base, llvm::ConstantInt::get(i64Type, 40),
                            addrName),
          ptrType, ptrName);
      return builder.CreateLoad(i64Type, pointer, canaryName);
    };
    llvm::LoadInst *canary =
        loadTlsCanary("tls.base", "tls.canary.addr", "tls.canary.ptr",
                      "tls.canary");
    llvm::StoreInst *scratchStore =
        storeRegister(builder, rax, canary, "RAX");
    llvm::Value *slot =
        builder.CreateConstGEP1_64(i8Type, frame, 136, "canary.slot.ptr");
    llvm::StoreInst *prologueSave = builder.CreateStore(canary, slot);
    builder.CreateCall(partialWrite,
                       {rax, llvm::ConstantInt::get(i32Type, 0),
                        llvm::ConstantInt::get(i64Type, 0)});
    llvm::StoreInst *zeroClearStore = nullptr;
    if (variant != GccVariant::MissingZeroClear) {
      uint64_t clearValue = variant == GccVariant::NonZeroClear ? 1 : 0;
      zeroClearStore = storeRegister(
          builder, rax, llvm::ConstantInt::get(i64Type, clearValue), "RAX");
    }
    llvm::Value *dynamicOffset = builder.CreateAdd(
        function->getArg(0), llvm::ConstantInt::get(i64Type, 64),
        "dynamic.offset");
    llvm::Value *dynamicPtr =
        builder.CreateGEP(i8Type, frame, dynamicOffset, "dynamic.ptr");
    llvm::LoadInst *dynamicLoad =
        builder.CreateLoad(i64Type, dynamicPtr, "dynamic.load");
    builder.CreateStore(dynamicLoad, sink);
    builder.CreateCall(escapeType, escapeSink, {dynamicPtr});
    if (variant == GccVariant::SecondTlsLoad) {
      llvm::LoadInst *secondCanary =
          loadTlsCanary("tls2.base", "tls2.canary.addr", "tls2.canary.ptr",
                        "tls2.canary");
      builder.CreateStore(secondCanary, sink);
    }
    if (variant == GccVariant::DirectSlotLoad) {
      llvm::LoadInst *slotLoad =
          builder.CreateLoad(i64Type, slot, "canary.slot.load");
      builder.CreateStore(slotLoad, sink);
    }
    if (variant == GccVariant::PtrToIntSlot) {
      llvm::Value *address =
          builder.CreatePtrToInt(slot, i64Type, "canary.slot.addr");
      builder.CreateStore(address, sink);
    }
    builder.CreateRetVoid();

    GccFixture fixture;
    fixture.Function = function;
    fixture.PrologueSave = llvm::WeakTrackingVH(prologueSave);
    fixture.ScratchStore = llvm::WeakTrackingVH(scratchStore);
    fixture.ZeroClearStore = llvm::WeakTrackingVH(zeroClearStore);
    fixture.DynamicLoad = llvm::WeakTrackingVH(dynamicLoad);
    return fixture;
  };

  GccFixture positive = build("gcc_orphan_positive", GccVariant::Positive);
  GccFixture missingZero =
      build("gcc_orphan_missing_zero", GccVariant::MissingZeroClear);
  GccFixture nonzero =
      build("gcc_orphan_nonzero_clear", GccVariant::NonZeroClear);
  GccFixture secondLoad =
      build("gcc_orphan_second_load", GccVariant::SecondTlsLoad);
  GccFixture directLoad =
      build("gcc_orphan_direct_load", GccVariant::DirectSlotLoad);
  GccFixture ptrToIntCase =
      build("gcc_orphan_ptrtoint", GccVariant::PtrToIntSlot);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  auto kept = [](const GccFixture &fixture, const char *prologueMessage,
                 const char *scratchMessage, const char *loadMessage) {
    bool ok = expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueSave) !=
            nullptr,
        prologueMessage);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.ScratchStore) !=
            nullptr,
        scratchMessage);
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"), loadMessage);
    return ok;
  };
  bool ok = expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(positive.PrologueSave) == nullptr,
      "GCC zeroed orphan kept the prologue canary save");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(positive.ScratchStore) == nullptr,
      "GCC zeroed orphan kept the scratch register store");
  ok &= expect(!hasRegisterLoad(*positive.Function, "FS_OFFSET"),
               "GCC zeroed orphan kept its FS_OFFSET load");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(positive.ZeroClearStore) !=
          nullptr,
      "GCC zeroed orphan erased the xor zero-clear store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::LoadInst>(positive.DynamicLoad) != nullptr,
      "GCC zeroed orphan erased the dynamic array load");
  ok &= expect(hasCallTo(*positive.Function, "gcc_orphan_escape_sink"),
               "GCC zeroed orphan erased the dynamic escape call");
  ok &= kept(missingZero, "missing xor clear erased the prologue canary save",
             "missing xor clear erased the scratch register store",
             "missing xor clear lost its FS_OFFSET load");
  ok &= kept(nonzero, "non-zero clear erased the prologue canary save",
             "non-zero clear erased the scratch register store",
             "non-zero clear lost its FS_OFFSET load");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(nonzero.ZeroClearStore) !=
          nullptr,
      "non-zero clear lost its clear store");
  ok &= kept(secondLoad, "second TLS load erased the prologue canary save",
             "second TLS load erased the scratch register store",
             "second TLS load lost its FS_OFFSET load");
  ok &= kept(directLoad, "direct slot load erased the prologue canary save",
             "direct slot load erased the scratch register store",
             "direct slot load lost its FS_OFFSET load");
  ok &= kept(ptrToIntCase, "slot ptrtoint erased the prologue canary save",
             "slot ptrtoint erased the scratch register store",
             "slot ptrtoint lost its FS_OFFSET load");
  return ok && verifyOk(module,
                        "module failed verifier after GCC orphan canary test");
}

// leave (mov rsp,rbp; pop rbp; rsp+=8) after push rbp;mov rbp,rsp, then a
// second prologue push rbp;mov rbp,rsp;push r14 and epilogue pop r14.
// mode 0 = restored frame pointer, 1 = RBP hit by partial_write before
// leave, 2 = RBP overwritten with a non-stack constant before leave.
bool testStackAddressAnalysisLeaveRestoresSecondPrologue() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-address-leave", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rbp->getType(), i32Type, 64, 32);

  struct LeaveFixture {
    llvm::Function *Function = nullptr;
    llvm::Value *PushR14Pointer = nullptr;
    llvm::Value *PopR14Pointer = nullptr;
    llvm::LoadInst *SecondPushRspLoad = nullptr;
  };
  auto build = [&](llvm::StringRef name, int mode) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    auto loadReg = [&](llvm::GlobalVariable *global, const char *valueName) {
      return builder.CreateLoad(i64Type, global, valueName);
    };
    auto storeReg = [&](llvm::Value *value, llvm::GlobalVariable *global) {
      builder.CreateStore(value, global);
    };
    auto addConst = [&](llvm::Value *value, int64_t offset,
                        const char *valueName) {
      return builder.CreateAdd(value,
                               llvm::ConstantInt::get(i64Type, offset),
                               valueName);
    };
    // First prologue: push rbp; mov rbp,rsp; sub rsp,16.
    llvm::Value *oldRbp = loadReg(rbp, "rbp.old");
    llvm::Value *firstPushAddr =
        addConst(loadReg(rsp, "rsp.first.push.load"), -8, "rsp.first.push");
    builder.CreateStore(oldRbp,
                        builder.CreateIntToPtr(firstPushAddr, ptrType,
                                               "rbp.first.slot.ptr"));
    storeReg(firstPushAddr, rsp);
    storeReg(loadReg(rsp, "rsp.first.frame.load"), rbp);
    storeReg(addConst(loadReg(rsp, "rsp.alloc.load"), -16, "rsp.alloc"), rsp);
    if (mode == 1) {
      builder.CreateCall(partialWrite,
                         {rbp, llvm::ConstantInt::get(i32Type, 0),
                          llvm::ConstantInt::get(i64Type, 0)});
    } else if (mode == 2) {
      storeReg(llvm::ConstantInt::get(i64Type, 0x1234), rbp);
    }
    // leave: mov rsp,rbp; pop rbp; rsp += 8.
    storeReg(loadReg(rbp, "rbp.leave.load"), rsp);
    llvm::Value *savedRbpPtr = builder.CreateIntToPtr(
        loadReg(rsp, "rsp.leave.load"), ptrType, "rbp.saved.ptr");
    storeReg(builder.CreateLoad(i64Type, savedRbpPtr, "rbp.restored"), rbp);
    storeReg(addConst(loadReg(rsp, "rsp.leave.up.load"), 8, "rsp.leave.up"),
             rsp);
    // Second prologue: push rbp; mov rbp,rsp; push r14.
    llvm::Value *secondOldRbp = loadReg(rbp, "rbp.second.old");
    llvm::Value *secondPushAddr = addConst(loadReg(rsp, "rsp.second.push.load"),
                                           -8, "rsp.second.push");
    builder.CreateStore(secondOldRbp,
                        builder.CreateIntToPtr(secondPushAddr, ptrType,
                                               "rbp.second.slot.ptr"));
    storeReg(secondPushAddr, rsp);
    storeReg(loadReg(rsp, "rsp.second.frame.load"), rbp);
    llvm::Value *r14Value = loadReg(r14, "r14.entry.load");
    llvm::LoadInst *secondPushRspLoad = loadReg(rsp, "rsp.r14.push.load");
    llvm::Value *pushR14Addr =
        addConst(secondPushRspLoad, -8, "rsp.r14.push");
    llvm::Value *pushR14Pointer =
        builder.CreateIntToPtr(pushR14Addr, ptrType, "r14.push.ptr");
    builder.CreateStore(r14Value, pushR14Pointer);
    storeReg(pushR14Addr, rsp);
    // Epilogue: pop r14.
    llvm::Value *popR14Pointer = builder.CreateIntToPtr(
        loadReg(rsp, "rsp.r14.pop.load"), ptrType, "r14.pop.ptr");
    storeReg(builder.CreateLoad(i64Type, popR14Pointer, "r14.restored"), r14);
    builder.CreateRetVoid();

    return LeaveFixture{function, pushR14Pointer, popR14Pointer,
                        secondPushRspLoad};
  };

  LeaveFixture positive = build("stack_address_leave_positive", 0);
  LeaveFixture partial = build("stack_address_leave_partial_rbp", 1);
  LeaveFixture constant = build("stack_address_leave_constant_rbp", 2);

  notdec::bin2llvm::NativeStackAddressAnalysis positiveAnalysis(
      *positive.Function, rsp, "RSP");
  std::optional<notdec::bin2llvm::NativeStackAddress> pushAddress =
      positiveAnalysis.addressForPointer(positive.PushR14Pointer);
  std::optional<notdec::bin2llvm::NativeStackAddress> popAddress =
      positiveAnalysis.addressForPointer(positive.PopR14Pointer);
  bool ok = expect(pushAddress.has_value() &&
                       pushAddress->Kind ==
                           notdec::bin2llvm::NativeStackAddressKind::
                               EntryStackPointer &&
                       pushAddress->Base == nullptr &&
                       pushAddress->Offset == -16,
                   "leave did not restore @RSP for the second prologue push r14");
  ok &= expect(popAddress == pushAddress,
               "second prologue push r14 and epilogue pop r14 slots differ");
  ok &= expect(positiveAnalysis.stackPointerBefore(
                   *positive.SecondPushRspLoad)
                   .value_or(notdec::bin2llvm::NativeStackAddress{
                       notdec::bin2llvm::NativeStackAddressKind::NativeFrame,
                       nullptr, 999})
                   .Offset == -8,
               "stack pointer before second push r14 was not restored via RBP");

  notdec::bin2llvm::NativeStackAddressAnalysis partialAnalysis(
      *partial.Function, rsp, "RSP");
  ok &= expect(!partialAnalysis.addressForPointer(partial.PushR14Pointer)
                    .has_value(),
               "partial_write to RBP left a stale frame coordinate for @RSP");
  notdec::bin2llvm::NativeStackAddressAnalysis constantAnalysis(
      *constant.Function, rsp, "RSP");
  ok &= expect(!constantAnalysis.addressForPointer(constant.PushR14Pointer)
                    .has_value(),
               "non-stack RBP overwrite left a stale frame coordinate for @RSP");
  return ok && verifyOk(module,
                        "module failed verifier after stack address leave test");
}

bool testDynamicAlignedStackFrameIsLocalized() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-dynamic-aligned-stack", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "aligned_stack_sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "dynamic_aligned_stack",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);

  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *frameBase = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -8, true), "rbp.frame.base");
  storeRegister(builder, rbp, frameBase, "RBP");
  // `and rsp, -32` on the pre-aligned stack pointer (entry -16).
  llvm::Value *preAlign = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
  llvm::Value *aligned = builder.CreateAnd(
      preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
  // `sub rsp, 64` expressed directly from the aligned base.
  llvm::Value *localAddress = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, -64, true),
      "aligned.local.addr");
  llvm::Value *localPtr =
      builder.CreateIntToPtr(localAddress, ptrType, "aligned.local.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 42), localPtr);
  builder.CreateStore(builder.CreateLoad(i64Type, localPtr, "aligned.local.load"),
                      sink);
  llvm::Value *leaAddress = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, -56, true), "aligned.lea.addr");
  llvm::Value *leaPtr =
      builder.CreateIntToPtr(leaAddress, ptrType, "aligned.lea.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 9), leaPtr);
  builder.CreateStore(builder.CreateLoad(i64Type, leaPtr, "aligned.lea.load"),
                      sink);
  // Tail: `lea -8(rbp), rsp` and a load through the restored stack pointer.
  llvm::LoadInst *rbpLoad =
      loadRegister(builder, rbp, "RBP", "rbp.tail.load");
  llvm::Value *tailAddress = builder.CreateAdd(
      rbpLoad, llvm::ConstantInt::get(i64Type, -8, true), "rsp.tail.addr");
  llvm::Value *tailPtr =
      builder.CreateIntToPtr(tailAddress, ptrType, "rsp.tail.ptr");
  builder.CreateStore(
      builder.CreateLoad(i64Type, tailPtr, "rsp.tail.load.value"), sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RBP", "RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  llvm::AllocaInst *alignedAlloca = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.aligned")) {
      alignedAlloca = alloca;
    }
  }
  return expect(summary.AccessesRewritten >= 1,
                "dynamic aligned stack accesses were not rewritten") &&
         expect(alignedAlloca != nullptr,
                "notdec_stack.aligned alloca was not created") &&
         expect(alignedAlloca != nullptr &&
                    alignedAlloca->getAlign() == llvm::Align(32),
                "notdec_stack.aligned alloca does not have align 32") &&
         expect(!hasRegisterLoad(*function, "RSP"),
                "dynamic aligned stack kept a RSP register read") &&
         expect(rsp->use_empty(),
                "dynamic aligned stack left @RSP uses after cleanup") &&
         verifyOk(module,
                  "module failed verifier after dynamic aligned stack test");
}

bool testAlignedStackFrameCanaryIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-aligned-canary", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *fsOffset =
      createRegisterGlobal(module, "FS_OFFSET");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail", module);

  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "aligned_stack_canary",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);
  llvm::IRBuilder<> builder(entry);

  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *preAlign = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
  llvm::Value *aligned = builder.CreateAnd(
      preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
  llvm::Value *canaryAddress = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, -8, true), "canary.addr");
  llvm::Value *canaryPtr =
      builder.CreateIntToPtr(canaryAddress, ptrType, "canary.ptr");
  llvm::LoadInst *fsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base_save");
  llvm::Value *fsAddress = builder.CreateAdd(
      fsBase, llvm::ConstantInt::get(i64Type, 40), "tls_canary_save_addr");
  llvm::Value *fsPtr =
      builder.CreateIntToPtr(fsAddress, ptrType, "tls_canary_save_ptr");
  llvm::LoadInst *canary =
      builder.CreateLoad(i64Type, fsPtr, "tls_canary_save");
  builder.CreateStore(canary, canaryPtr);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, canaryPtr, "saved_canary");
  llvm::LoadInst *fsBaseCheck =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base");
  llvm::Value *fsCheckAddress = builder.CreateAdd(
      fsBaseCheck, llvm::ConstantInt::get(i64Type, 40), "tls_canary_addr");
  llvm::Value *fsCheckPtr =
      builder.CreateIntToPtr(fsCheckAddress, ptrType, "tls_canary_ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(i64Type, fsCheckPtr, "tls_canary");
  llvm::Value *same = builder.CreateICmpEQ(savedCanary, tlsCanary, "canary_same");
  builder.CreateCondBr(same, success, failBlock);
  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool hadAlignedAlloca = hasNamedAlloca(*function, "notdec_stack.aligned");
  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(hadAlignedAlloca,
                "aligned canary slot was not localized to notdec_stack.aligned") &&
         expect(summary.CanaryChecksRemoved == 1,
                "aligned stack canary check was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "aligned stack canary fail call was kept") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "aligned stack canary kept the FS_OFFSET load") &&
         verifyOk(module,
                  "module failed verifier after aligned canary test");
}

bool testDynamicAlignedStackSkippedWhenEntryBelowPreAlign() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-aligned-entry-below", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "aligned_entry_below_sink");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "aligned_entry_below", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *preAlign = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
  llvm::Value *aligned = builder.CreateAnd(
      preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
  llvm::Value *entryAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -32, true), "entry.addr");
  llvm::Value *entryPtr =
      builder.CreateIntToPtr(entryAddress, ptrType, "entry.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), entryPtr);
  builder.CreateStore(
      builder.CreateLoad(i64Type, entryPtr, "entry.load"), sink);
  llvm::Value *alignedAddress = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, -64, true), "aligned.addr");
  auto *alignedPtr = llvm::cast<llvm::IntToPtrInst>(
      builder.CreateIntToPtr(alignedAddress, ptrType, "aligned.ptr"));
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 42), alignedPtr);
  builder.CreateStore(
      builder.CreateLoad(i64Type, alignedPtr, "aligned.load"), sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  return expect(hasNamedAlloca(*function, "notdec_stack.native"),
                "entry stack accesses were not localized in aligned-negative test") &&
         expect(!hasNamedAlloca(*function, "notdec_stack.aligned"),
                "aligned frame was created despite entry access below preAlign") &&
         expect(alignedPtr->getParent() != nullptr &&
                    llvm::isa<llvm::IntToPtrInst>(alignedPtr),
                "aligned access was rewritten despite overlapping entry frame") &&
         verifyOk(module,
                  "module failed verifier after aligned entry-below test");
}

bool testDynamicAlignedStackSkippedOnNonNegativeAccess() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-aligned-nonnegative", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "aligned_nonnegative_sink");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "aligned_nonnegative", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *preAlign = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
  llvm::Value *aligned = builder.CreateAnd(
      preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
  llvm::Value *alignedAddress = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, -64, true), "aligned.addr");
  auto *alignedPtr = llvm::cast<llvm::IntToPtrInst>(
      builder.CreateIntToPtr(alignedAddress, ptrType, "aligned.ptr"));
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 42), alignedPtr);
  builder.CreateStore(
      builder.CreateLoad(i64Type, alignedPtr, "aligned.load"), sink);
  llvm::Value *badAddress = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, 8, true), "aligned.bad.addr");
  auto *badPtr = llvm::cast<llvm::IntToPtrInst>(
      builder.CreateIntToPtr(badAddress, ptrType, "aligned.bad.ptr"));
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 9), badPtr);
  builder.CreateStore(builder.CreateLoad(i64Type, badPtr, "aligned.bad.load"),
                      sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  return expect(!hasNamedAlloca(*function, "notdec_stack.aligned"),
                "aligned frame was created despite nonnegative aligned access") &&
         expect(alignedPtr->getParent() != nullptr &&
                    llvm::isa<llvm::IntToPtrInst>(alignedPtr),
                "aligned access was rewritten despite nonnegative access") &&
         expect(badPtr->getParent() != nullptr &&
                    llvm::isa<llvm::IntToPtrInst>(badPtr),
                "nonnegative aligned access was rewritten") &&
         verifyOk(module,
                  "module failed verifier after aligned nonnegative test");
}

bool testFrameTailSentinelIsRewrittenInCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-frame-tail-sentinel", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sentinel_sink");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "frame_tail_sentinel", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::IRBuilder<> builder(entry);

  auto *storage = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 64), nullptr,
      "notdec_stack.native");
  storage->setAlignment(llvm::Align(16));
  llvm::Value *sentinelSlot = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), storage,
      llvm::ConstantInt::get(i64Type, 8), "sentinel.slot.ptr");
  llvm::Value *baseSlot = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), storage,
      llvm::ConstantInt::get(i64Type, 16), "base.slot.ptr");
  llvm::Value *basePtr = builder.CreateInBoundsGEP(
      llvm::Type::getInt8Ty(context), storage,
      llvm::ConstantInt::get(i64Type, 24), "base.ptr");
  builder.CreateStore(builder.CreatePtrToInt(basePtr, i64Type, "base.int"),
                      baseSlot);
  llvm::LoadInst *baseLoaded =
      builder.CreateLoad(i64Type, baseSlot, "base.loaded");
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *sentinel = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 55, true), "sentinel.addr");
  builder.CreateStore(sentinel, sentinelSlot);
  builder.CreateBr(loop);

  builder.SetInsertPoint(loop);
  auto *current = builder.CreatePHI(i64Type, 2, "loop.cur");
  llvm::LoadInst *sentinelLoad =
      builder.CreateLoad(i64Type, sentinelSlot, "sentinel.loaded");
  llvm::Value *done = builder.CreateICmpEQ(current, sentinelLoad, "sentinel.eq");
  llvm::Value *diff =
      builder.CreateSub(sentinelLoad, current, "sentinel.diff");
  builder.CreateStore(diff, sink);
  llvm::Value *next = builder.CreateAdd(
      current, llvm::ConstantInt::get(i64Type, 128, true), "loop.next");
  builder.CreateCondBr(done, success, loop);
  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  current->addIncoming(baseLoaded, entry);
  current->addIncoming(next, loop);

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool sentinelRewritten = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr ||
        store->getPointerOperand()->stripPointerCasts() != sentinelSlot) {
      continue;
    }
    auto *value = llvm::dyn_cast<llvm::PtrToIntInst>(store->getValueOperand());
    auto *gep = value == nullptr
                    ? nullptr
                    : llvm::dyn_cast<llvm::GetElementPtrInst>(
                          value->getPointerOperand()->stripPointerCasts());
    sentinelRewritten = gep != nullptr && !gep->isInBounds() &&
                        gep->hasName() &&
                        gep->getName().contains("sentinel.ptr");
  }
  return expect(summary.AccessesRewritten >= 1,
                "frame-tail sentinel was not rewritten") &&
         expect(sentinelRewritten,
                "frame-tail sentinel was not rewritten to a non-inbounds GEP") &&
         expect(!hasRegisterLoad(*function, "RSP"),
                "frame-tail sentinel kept a RSP register read") &&
         expect(rsp->use_empty(),
                "frame-tail sentinel left @RSP uses after cleanup") &&
         verifyOk(module,
                  "module failed verifier after frame-tail sentinel test");
}

bool testFrameTailSentinelEscapeIsKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-frame-tail-sentinel-escape", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sentinel_escape_sink");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *calleeType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage,
      "sentinel_escape_callee", module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "frame_tail_sentinel_escape",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  auto *storage = builder.CreateAlloca(
      llvm::ArrayType::get(llvm::Type::getInt8Ty(context), 64), nullptr,
      "notdec_stack.native");
  storage->setAlignment(llvm::Align(16));
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *dereferenced = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8, true), "sentinel.deref.addr");
  auto *dereferencedPtr = llvm::cast<llvm::IntToPtrInst>(
      builder.CreateIntToPtr(dereferenced, ptrType, "sentinel.deref.ptr"));
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 3), dereferencedPtr);
  builder.CreateStore(
      builder.CreateLoad(i64Type, dereferencedPtr, "sentinel.deref.load"),
      sink);
  llvm::Value *passed = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, 8, true), "sentinel.call.addr");
  auto *call = builder.CreateCall(calleeType, callee, {passed});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);
  return expect(summary.AccessesRewritten == 0,
                "escaped frame-tail sentinel was rewritten") &&
         expect(!functionHasInstructionNameContaining(*function, "sentinel.ptr") &&
                    !functionHasInstructionNameContaining(*function,
                                                          "sentinel.int"),
                "escaped frame-tail sentinel gained a frame GEP rewrite") &&
         expect(hasRegisterLoad(*function, "RSP"),
                "escaped frame-tail sentinel lost its RSP read") &&
         expect(call->getArgOperand(0) == passed,
                "frame-tail sentinel call argument was rewritten") &&
         expect(llvm::isa<llvm::IntToPtrInst>(dereferencedPtr) &&
                    dereferencedPtr->getParent() != nullptr,
                "frame-tail sentinel dereference was rewritten") &&
         verifyOk(module,
                  "module failed verifier after sentinel escape test");
}

// Live canary diff: `sub %saved, %fs:0x28` is stored to @RAX and the success
// block (an inlined tail call) reads @RAX, so the diff store is not dead.
// Removing the fail edge proves saved == tls on the success path, hence the
// store must be rewritten to constant 0 instead of keeping %diff (and with
// it the FS_OFFSET and saved-slot loads) alive.
bool testLiveCanaryDiffStoreIsZeroedOnSuccess() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-live-diff-zero", context);
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "live_canary_diff_sink");
  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "live_canary_diff_epilogue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  auto *stack = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, stack, llvm::ConstantInt::get(i64Type, 24), "saved_canary_ptr");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base_save");
  llvm::Value *prologuePointer = builder.CreateIntToPtr(
      builder.CreateAdd(prologueBase, llvm::ConstantInt::get(i64Type, 40),
                        "tls_canary_save_addr"),
      llvm::PointerType::get(context, 0), "tls_canary_save_ptr");
  llvm::Value *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls_canary_save");
  builder.CreateStore(prologueCanary, slot);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, slot, "saved_canary");
  storeRegister(builder, rax, savedLoad, "RAX");
  llvm::LoadInst *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "fs_base");
  llvm::Value *tlsPointer = builder.CreateIntToPtr(
      builder.CreateAdd(tlsBase, llvm::ConstantInt::get(i64Type, 40),
                        "tls_canary_addr"),
      llvm::PointerType::get(context, 0), "tls_canary_ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(i64Type, tlsPointer, "tls_canary");
  llvm::Value *diff = builder.CreateSub(savedLoad, tlsCanary, "canary_diff");
  llvm::StoreInst *diffStore = storeRegister(builder, rax, diff, "RAX");
  llvm::Value *zero64 = llvm::ConstantInt::get(i64Type, 0);
  llvm::Value *one64 = llvm::ConstantInt::get(i64Type, 1);
  storeRegister(builder, sf,
                builder.CreateSExt(builder.CreateICmpSLT(diff, zero64),
                                   i8Type),
                "SF", 1);
  storeRegister(builder, pf,
                builder.CreateZExt(builder.CreateICmpEQ(
                                       builder.CreateAnd(diff, one64), zero64),
                                   i8Type),
                "PF", 1);
  storeRegister(builder, zf,
                builder.CreateZExt(builder.CreateICmpEQ(diff, zero64), i8Type),
                "ZF", 1);
  builder.CreateCondBr(builder.CreateICmpEQ(savedLoad, tlsCanary), success,
                       failBlock);

  builder.SetInsertPoint(success);
  llvm::LoadInst *observable =
      loadRegister(builder, rax, "RAX", "canary_diff_out");
  builder.CreateStore(observable, sink);
  builder.CreateRetVoid();

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  llvm::WeakTrackingVH diffStoreHandle(diffStore);
  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  auto *remainingStore =
      llvm::dyn_cast_or_null<llvm::StoreInst>(diffStoreHandle);
  auto *storedValue = remainingStore != nullptr
                          ? llvm::dyn_cast<llvm::ConstantInt>(
                                remainingStore->getValueOperand())
                          : nullptr;
  return expect(summary.CanaryChecksRemoved == 1,
                "live canary diff check was not removed") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "live canary diff kept the fail call") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "live canary diff kept the FS_OFFSET load") &&
         expect(remainingStore != nullptr && storedValue != nullptr &&
                    storedValue->isZero(),
                "live canary diff store was not rewritten to constant 0") &&
         expect(countStoresTo(*function, rax) == 1,
                "live canary diff kept the preceding saved RAX store") &&
         verifyOk(module,
                  "module failed verifier after live canary diff zeroing");
}

struct SingleUserOrphanFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH CanaryStore;
};

// Post-SSA orphan shape: no __stack_chk_fail in the function, the TLS canary
// load in a non-entry block feeds exactly one store to a constant
// notdec_stack.native slot, and an unknown-offset frame pointer escapes to
// an external call (which makes orphanCanaryStoreIsSafe bail out without
// being a direct reader of the slot).
SingleUserOrphanFixture createSingleUserOrphanCanaryFunction(
    llvm::Module &module, llvm::StringRef name, bool keepReader) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "single_user_orphan_sink");
  auto *consumerType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false);
  llvm::Function *consumer = llvm::Function::Create(
      consumerType, llvm::GlobalValue::ExternalLinkage,
      "single_user_orphan_consumer", module);
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *tail =
      llvm::BasicBlock::Create(context, "tail_prologue", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 192), nullptr, "notdec_stack.native");
  builder.CreateBr(tail);

  builder.SetInsertPoint(tail);
  llvm::Value *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
  llvm::Value *canaryPointer = builder.CreateIntToPtr(
      builder.CreateAdd(tlsBase, llvm::ConstantInt::get(i64Type, 40),
                        "tls.canary.addr"),
      ptrType, "tls.canary.ptr");
  llvm::LoadInst *canary =
      builder.CreateLoad(i64Type, canaryPointer, "tls.canary");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 24, "canary.slot.ptr");
  llvm::StoreInst *canaryStore = builder.CreateStore(canary, slot);
  if (keepReader) {
    llvm::Value *saved =
        builder.CreateLoad(i64Type, slot, "canary.slot.load");
    builder.CreateStore(saved, sink);
  }
  llvm::Value *unknownPtr = builder.CreateGEP(i8Type, frame,
                                              function->getArg(0), "unknown.ptr");
  builder.CreateCall(consumerType, consumer, {unknownPtr});
  builder.CreateRetVoid();

  SingleUserOrphanFixture fixture;
  fixture.Function = function;
  fixture.CanaryStore = llvm::WeakTrackingVH(canaryStore);
  return fixture;
}

bool testSingleUserNonEntryOrphanCanaryStoreIsErased() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-single-user-orphan-canary", context);
  attachTestAbi(module);
  SingleUserOrphanFixture fixture =
      createSingleUserOrphanCanaryFunction(module, "single_user_orphan", false);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) ==
                    nullptr,
                "single-user non-entry orphan canary store was kept") &&
         expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "single-user orphan canary kept its FS_OFFSET load") &&
         expect(hasCallTo(*fixture.Function, "single_user_orphan_consumer"),
                "single-user orphan cleanup removed the escape call") &&
         verifyOk(module,
                  "module failed verifier after single-user orphan cleanup");
}

bool testSingleUserOrphanCanaryStoreKeptWhenSlotIsRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-single-user-orphan-canary-read", context);
  attachTestAbi(module);
  SingleUserOrphanFixture fixture =
      createSingleUserOrphanCanaryFunction(module, "single_user_orphan_read",
                                           true);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) !=
                    nullptr,
                "orphan canary store with a live slot load was erased") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "orphan canary store with a live slot load lost FS_OFFSET") &&
         verifyOk(module,
                  "module failed verifier after single-user orphan keep");
}

// 语义修复：函数仍有未匹配的 __stack_chk_fail 检查时，即使尾声通过独立
// 寄存器（不派生自 alloca）读取保存的 canary，alias 分析看不到它和
// frame 的关系，序言 canary store 也绝不能被 orphan 清理误删。
struct UnmatchedFailCanaryFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
};

UnmatchedFailCanaryFixture
createUnmatchedFailCanaryFunction(llvm::Module &module) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "unmatched_fail_prologue_canary", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.canary.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.canary.save");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *frameRegister =
      loadRegister(builder, r14, "R14", "saved.frame.base");
  llvm::Value *savedAddress = builder.CreateAdd(
      frameRegister, llvm::ConstantInt::get(i64Type, 56),
      "saved.canary.addr");
  llvm::Value *savedPointer =
      builder.CreateIntToPtr(savedAddress, ptrType, "saved.canary.ptr");
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, savedPointer, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.canary.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.canary.check");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  UnmatchedFailCanaryFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  return fixture;
}

bool testOrphanCanaryStoreKeptWhileStackCheckFailRemains() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-unmatched-fail", context);
  attachTestAbi(module);
  UnmatchedFailCanaryFixture fixture =
      createUnmatchedFailCanaryFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "unmatched stack canary check was unexpectedly removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                    nullptr,
                "orphan cleanup erased the prologue canary store while "
                "__stack_chk_fail remained") &&
         expect(hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "unmatched stack canary fail call was removed") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "unmatched stack canary FS_OFFSET load was removed") &&
         verifyOk(module,
                  "module failed verifier after unmatched-fail canary test");
}

// Post-SSA inttoptr(ptrtoint) 形态：序言存 canary 到 gep %frame, 232，
// 尾声通过 inttoptr(add(ptrtoint(gep %frame, 16), 216)) 加载同一槽位。
struct IntToPtrCanaryFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
};

IntToPtrCanaryFixture createIntToPtrCanaryCheckFunction(llvm::Module &module) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *failType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "inttoptr_ptrtoint_canary_epilogue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 512), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 232, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.canary.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.canary.save");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::Value *baseGep =
      builder.CreateConstGEP1_64(i8Type, frame, 16, "slot.base.ptr");
  llvm::Value *baseInteger =
      builder.CreatePtrToInt(baseGep, i64Type, "slot.base.int");
  llvm::Value *slotInteger = builder.CreateAdd(
      baseInteger, llvm::ConstantInt::get(i64Type, 216), "slot.addr");
  llvm::Value *savedPointer =
      builder.CreateIntToPtr(slotInteger, ptrType, "slot.ptr");
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, savedPointer, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.canary.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.canary.check");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  IntToPtrCanaryFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  return fixture;
}

bool testIntToPtrFrameSlotCanaryCheckIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-inttoptr-ptrtoint", context);
  attachTestAbi(module);
  IntToPtrCanaryFixture fixture =
      createIntToPtrCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "inttoptr(ptrtoint) frame-slot canary check was not removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) ==
                    nullptr,
                "inttoptr(ptrtoint) matching kept the prologue canary store") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "inttoptr(ptrtoint) canary check kept the fail call") &&
         expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "inttoptr(ptrtoint) canary check kept the FS_OFFSET load") &&
         verifyOk(module,
                  "module failed verifier after inttoptr(ptrtoint) canary test");
}

struct FailOnlyWrapperCanaryFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
};

FailOnlyWrapperCanaryFixture
createFailOnlyWrapperCanaryFunction(llvm::Module &module) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *wrapper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "local_fail_wrapper",
      module);
  llvm::BasicBlock *wrapperEntry =
      llvm::BasicBlock::Create(context, "entry", wrapper);
  llvm::IRBuilder<> wrapperBuilder(wrapperEntry);
  wrapperBuilder.CreateCall(voidType, failFunction, {});
  wrapperBuilder.CreateUnreachable();

  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "fail_only_wrapper_prologue_canary", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.canary.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.canary.save");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  builder.CreateCall(voidType, wrapper, {});
  builder.CreateRetVoid();

  FailOnlyWrapperCanaryFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  return fixture;
}

bool testFailOnlyWrapperBlocksOrphanCanaryCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-fail-wrapper", context);
  attachTestAbi(module);
  FailOnlyWrapperCanaryFixture fixture =
      createFailOnlyWrapperCanaryFunction(module);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                 nullptr,
             "fail-only wrapper was not treated as a stack check fail sink") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "fail-only wrapper canary check lost the FS_OFFSET load") &&
         expect(hasCallTo(*fixture.Function, "local_fail_wrapper"),
                "fail-only wrapper call was removed") &&
         verifyOk(
             module,
             "module failed verifier after fail-only wrapper canary test");
}

struct AliasFailCallOrphanFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
};

llvm::Function *createDefinedStackFailFunction(llvm::Module &module,
                                               llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateUnreachable();
  return function;
}

AliasFailCallOrphanFixture createOrphanCanaryWithCallTarget(
    llvm::Module &module, llvm::StringRef name, llvm::Value *callTarget,
    llvm::FunctionType *callType) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = module.getGlobalVariable("FS_OFFSET");
  if (fsOffset == nullptr) {
    fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  }
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  builder.CreateCall(callType, callTarget, {});
  builder.CreateRetVoid();

  AliasFailCallOrphanFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  return fixture;
}

bool testAliasAndPointerCastFailCallsKeepOrphanCanaryStore() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-canary-alias-fail-local", context);
    attachTestAbi(module);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *localFail =
        createDefinedStackFailFunction(module, "__stack_chk_fail_local");
    llvm::GlobalAlias *alias =
        llvm::GlobalAlias::create("alias_stack_chk_fail_local", localFail);
    AliasFailCallOrphanFixture fixture = createOrphanCanaryWithCallTarget(
        module, "alias_fail_local_orphan_canary", alias, voidType);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
            nullptr,
        "GlobalAlias to __stack_chk_fail_local did not keep orphan canary "
        "store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "GlobalAlias fail-local test lost the FS_OFFSET load");
    ok &= verifyOk(
        module, "module failed verifier after alias fail-local canary test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-canary-cast-smash", context);
    attachTestAbi(module);
    llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *smash = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, "__stack_smash_handler",
        module);
    llvm::Constant *castTarget = llvm::ConstantExpr::getGetElementPtr(
        i8Type, smash, llvm::ConstantInt::get(i64Type, 0));
    AliasFailCallOrphanFixture fixture = createOrphanCanaryWithCallTarget(
        module, "cast_smash_orphan_canary", castTarget, voidType);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
            nullptr,
        "pointer-cast call to __stack_smash_handler did not keep orphan "
        "canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "pointer-cast smash-handler test lost the FS_OFFSET load");
    ok &= verifyOk(
        module,
        "module failed verifier after pointer-cast smash-handler canary test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-canary-cast-fail-local", context);
    attachTestAbi(module);
    llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *localFail =
        createDefinedStackFailFunction(module, "__stack_chk_fail_local");
    llvm::Constant *castTarget = llvm::ConstantExpr::getGetElementPtr(
        i8Type, localFail, llvm::ConstantInt::get(i64Type, 0));
    AliasFailCallOrphanFixture fixture = createOrphanCanaryWithCallTarget(
        module, "cast_fail_local_orphan_canary", castTarget, voidType);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
            nullptr,
        "pointer-cast call to __stack_chk_fail_local did not keep orphan "
        "canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "pointer-cast fail-local test lost the FS_OFFSET load");
    ok &= verifyOk(
        module,
        "module failed verifier after pointer-cast fail-local canary test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-canary-alias-smash-chain", context);
    attachTestAbi(module);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *smash =
        createDefinedStackFailFunction(module, "__stack_smash_handler");
    llvm::GlobalAlias *firstAlias =
        llvm::GlobalAlias::create("alias_smash_handler_inner", smash);
    llvm::GlobalAlias *secondAlias = llvm::GlobalAlias::create(
        "alias_smash_handler_outer", firstAlias);
    AliasFailCallOrphanFixture fixture = createOrphanCanaryWithCallTarget(
        module, "chained_alias_smash_orphan_canary", secondAlias, voidType);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
            nullptr,
        "chained GlobalAlias to __stack_smash_handler did not keep orphan "
        "canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "chained alias smash-handler test lost the FS_OFFSET load");
    ok &= verifyOk(
        module,
        "module failed verifier after chained alias smash-handler canary test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-canary-wrapper-alias-fail", context);
    attachTestAbi(module);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *fail =
        createDefinedStackFailFunction(module, "__stack_chk_fail");
    llvm::GlobalAlias *failAlias =
        llvm::GlobalAlias::create("alias_stack_chk_fail", fail);
    llvm::Function *wrapper = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        "alias_calling_fail_wrapper", module);
    llvm::BasicBlock *wrapperEntry =
        llvm::BasicBlock::Create(context, "entry", wrapper);
    llvm::IRBuilder<> wrapperBuilder(wrapperEntry);
    wrapperBuilder.CreateCall(voidType, failAlias, {});
    wrapperBuilder.CreateUnreachable();
    AliasFailCallOrphanFixture fixture = createOrphanCanaryWithCallTarget(
        module, "wrapper_alias_orphan_canary", wrapper, voidType);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
            nullptr,
        "fail-only wrapper calling __stack_chk_fail through alias did not keep "
        "orphan canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "wrapper alias fail test lost the FS_OFFSET load");
    ok &= verifyOk(
        module,
        "module failed verifier after wrapper alias fail canary test");
  }
  return ok;
}

struct CanaryPrologueSlotNegativeFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
};

CanaryPrologueSlotNegativeFixture createCanaryPrologueSlotNegativeFunction(
    llvm::Module &module, llvm::StringRef name, bool narrowStore,
    bool truncatedAddress, bool noAddTruncatedAddress = false) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *failType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *sideFail =
      llvm::BasicBlock::Create(context, "side_fail", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 512), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 232, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.canary.save.ptr");
  llvm::StoreInst *prologueStore = nullptr;
  if (narrowStore) {
    llvm::LoadInst *prologueCanary = builder.CreateLoad(
        i32Type, prologuePointer, "tls.canary.save.narrow");
    prologueStore = builder.CreateStore(prologueCanary, slot);
  } else {
    llvm::LoadInst *prologueCanary =
        builder.CreateLoad(i64Type, prologuePointer, "tls.canary.save");
    prologueStore = builder.CreateStore(prologueCanary, slot);
  }
  auto *sideCond = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(name) + ".side_cond").str());
  llvm::LoadInst *cond = builder.CreateLoad(
      llvm::Type::getInt1Ty(context), sideCond, "side.cond");
  builder.CreateCondBr(cond, sideFail, check);

  builder.SetInsertPoint(sideFail);
  builder.CreateBr(failBlock);

  builder.SetInsertPoint(check);
  llvm::Value *savedPointer = nullptr;
  if (noAddTruncatedAddress) {
    llvm::Value *truncatedSlot =
        builder.CreateConstGEP1_64(i8Type, frame, 232, "slot.ptr.truncated");
    llvm::Value *narrowInteger = builder.CreatePtrToInt(
        truncatedSlot, i32Type, "slot.ptr.int32");
    llvm::Value *widened = builder.CreateZExt(
        narrowInteger, i64Type, "slot.ptr.zext");
    savedPointer =
        builder.CreateIntToPtr(widened, ptrType, "truncated.slot.ptr");
  } else {
    llvm::Value *baseGep =
        builder.CreateConstGEP1_64(i8Type, frame, 16, "slot.base.ptr");
    llvm::Value *slotInteger = nullptr;
    if (truncatedAddress) {
      llvm::Value *baseInteger32 = builder.CreatePtrToInt(
          baseGep, i32Type, "slot.base.int32");
      llvm::Value *widened =
          builder.CreateZExt(baseInteger32, i64Type, "slot.base.zext");
      slotInteger = builder.CreateAdd(
          widened, llvm::ConstantInt::get(i64Type, 216), "slot.addr");
    } else {
      llvm::Value *baseInteger =
          builder.CreatePtrToInt(baseGep, i64Type, "slot.base.int");
      slotInteger = builder.CreateAdd(
          baseInteger, llvm::ConstantInt::get(i64Type, 216), "slot.addr");
    }
    savedPointer =
        builder.CreateIntToPtr(slotInteger, ptrType, "slot.ptr");
  }
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, savedPointer, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.canary.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.canary.check");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  CanaryPrologueSlotNegativeFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  return fixture;
}

bool testTruncatedPtrToIntZExtCanarySlotIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-truncated-slot", context);
  attachTestAbi(module);
  CanaryPrologueSlotNegativeFixture fixture =
      createCanaryPrologueSlotNegativeFunction(
          module, "truncated_ptrtoint_zext_canary", /*narrowStore=*/false,
          /*truncatedAddress=*/true);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "truncated canary address was accepted as a frame slot") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                 nullptr,
             "truncated ptrtoint/zext address matched the prologue canary "
             "store") &&
         expect(hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "truncated canary test lost the remaining fail call") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "truncated canary test lost the FS_OFFSET load") &&
         verifyOk(module,
                  "module failed verifier after truncated canary slot test");
}

bool testTruncatedPtrToIntZExtCanarySlotWithoutAddIsRejected() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-truncated-slot-no-add", context);
  attachTestAbi(module);
  CanaryPrologueSlotNegativeFixture fixture =
      createCanaryPrologueSlotNegativeFunction(
          module, "truncated_no_add_canary", /*narrowStore=*/false,
          /*truncatedAddress=*/false, /*noAddTruncatedAddress=*/true);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "no-add truncated canary address was accepted as a frame slot") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                 nullptr,
             "no-add truncated address matched the prologue canary store") &&
         expect(hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "no-add truncated canary test lost the remaining fail call") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "no-add truncated canary test lost the FS_OFFSET load") &&
         verifyOk(
             module,
             "module failed verifier after no-add truncated canary slot test");
}

bool testNarrowCanaryStoreDoesNotPairWithWideLoad() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-narrow-store", context);
  attachTestAbi(module);
  CanaryPrologueSlotNegativeFixture fixture =
      createCanaryPrologueSlotNegativeFunction(
          module, "narrow_store_wide_load_canary", /*narrowStore=*/true,
          /*truncatedAddress=*/false);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "narrow-store canary check was not removed") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                 nullptr,
             "narrow canary store paired with wide saved load") &&
         expect(hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "narrow-store canary test lost the remaining fail call") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "narrow-store canary test lost the FS_OFFSET load") &&
         verifyOk(module,
                  "module failed verifier after narrow canary store test");
}

struct SecondActiveCanarySlotLoadFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
  llvm::WeakTrackingVH ExtraLoad;
};

SecondActiveCanarySlotLoadFixture
createSecondActiveCanarySlotLoadFunction(llvm::Module &module) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "second_active_canary_slot_sink");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "second_active_canary_slot_load", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, slot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  llvm::LoadInst *extraLoad =
      builder.CreateLoad(i64Type, slot, "success.saved.canary");
  builder.CreateStore(extraLoad, sink);
  builder.CreateRetVoid();

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  SecondActiveCanarySlotLoadFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  fixture.ExtraLoad = llvm::WeakTrackingVH(extraLoad);
  return fixture;
}

bool testSecondActiveCanarySlotLoadKeepsPrologueStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-second-active-load", context);
  attachTestAbi(module);
  SecondActiveCanarySlotLoadFixture fixture =
      createSecondActiveCanarySlotLoadFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "canary check with a second active slot load was not removed") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                 nullptr,
             "second active slot load allowed the prologue canary store to be "
             "erased") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.ExtraLoad) !=
                    nullptr,
                "second active slot load was unexpectedly removed") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "second active slot load lost the prologue FS_OFFSET load") &&
         verifyOk(module,
                  "module failed verifier after second active slot load test");
}

bool testSamePointerNarrowCanaryStoreDoesNotPairWithWideLoad() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-same-pointer-narrow", context);
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "same_pointer_narrow_canary_store", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary = builder.CreateLoad(
      i32Type, prologuePointer, "tls.save.canary.narrow");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  llvm::WeakTrackingVH prologueStoreHandle(prologueStore);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, slot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  // Keep one fail call alive on the success path so orphan cleanup cannot
  // mask whether the narrow store was paired with the wide saved load.
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(
             summary.CanaryChecksRemoved == 1,
             "same-pointer narrow canary check was not removed") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(prologueStoreHandle) !=
                 nullptr,
             "same-pointer narrow i32 canary store paired with wide i64 load") &&
         expect(hasRegisterLoad(*function, "FS_OFFSET"),
                "same-pointer narrow canary test lost the FS_OFFSET load") &&
         expect(hasCallTo(*function, "__stack_chk_fail"),
                "same-pointer narrow canary test lost the remaining fail call") &&
         verifyOk(module,
                  "module failed verifier after same-pointer narrow test");
}

struct ExplicitCanaryOverwriteFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
  llvm::WeakTrackingVH OverwriteStore;
};

ExplicitCanaryOverwriteFixture
createExplicitCanaryOverwriteFunction(llvm::Module &module) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "explicit_canary_slot_overwrite", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  llvm::StoreInst *overwriteStore =
      builder.CreateStore(llvm::ConstantInt::get(i64Type, 0), slot);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, slot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  // Keep one fail call alive on the success path so orphan cleanup cannot
  // mask whether the prologue store was paired across the overwrite.
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  ExplicitCanaryOverwriteFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  fixture.OverwriteStore = llvm::WeakTrackingVH(overwriteStore);
  return fixture;
}

bool testExplicitCanarySlotOverwritePreventsPairing() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-explicit-overwrite", context);
  attachTestAbi(module);
  ExplicitCanaryOverwriteFixture fixture =
      createExplicitCanaryOverwriteFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(
             summary.CanaryChecksRemoved == 1,
             "canary check with explicit slot overwrite was not removed") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                 nullptr,
             "prologue canary store paired across an explicit slot overwrite") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.OverwriteStore) !=
                 nullptr,
             "explicit slot overwrite store was unexpectedly removed") &&
         expect(hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "explicit canary overwrite test lost the remaining fail call") &&
         verifyOk(
             module,
             "module failed verifier after explicit canary overwrite test");
}

struct UnreachableCanaryCheckFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH PrologueStore;
};

UnreachableCanaryCheckFixture
createUnreachableCanaryCheckFunction(llvm::Module &module) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *failType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      failType, llvm::GlobalValue::ExternalLinkage,
      "unreachable_canary_check_prologue", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *sideFail =
      llvm::BasicBlock::Create(context, "side_fail", function);
  llvm::BasicBlock *entryExit =
      llvm::BasicBlock::Create(context, "entry.exit", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);
  llvm::BasicBlock *unreachableCheck =
      llvm::BasicBlock::Create(context, "unreachable.check", function);
  llvm::BasicBlock *unreachableSuccess =
      llvm::BasicBlock::Create(context, "unreachable.success", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.canary.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.canary.save");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  auto *sideCond = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "unreachable_canary_check.side_cond");
  llvm::LoadInst *cond = builder.CreateLoad(
      llvm::Type::getInt1Ty(context), sideCond, "side.cond");
  builder.CreateCondBr(cond, sideFail, entryExit);

  builder.SetInsertPoint(sideFail);
  builder.CreateBr(failBlock);
  builder.SetInsertPoint(entryExit);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failType, failFunction, {});
  builder.CreateUnreachable();

  builder.SetInsertPoint(unreachableCheck);
  llvm::Value *savedSlot =
      builder.CreateConstGEP1_64(i8Type, frame, 56, "unreachable.slot");
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, savedSlot, "unreachable.saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.unreachable");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40),
      "tls.canary.unreachable.addr");
  llvm::Value *checkPointer = builder.CreateIntToPtr(
      checkAddress, ptrType, "tls.canary.unreachable.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.canary.unreachable");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.unreachable.same"),
      unreachableSuccess, failBlock);
  builder.SetInsertPoint(unreachableSuccess);
  builder.CreateRetVoid();

  UnreachableCanaryCheckFixture fixture;
  fixture.Function = function;
  fixture.PrologueStore = llvm::WeakTrackingVH(prologueStore);
  return fixture;
}

bool testUnreachableCanaryCheckKeepsReachablePrologueStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-unreachable-check", context);
  attachTestAbi(module);
  UnreachableCanaryCheckFixture fixture =
      createUnreachableCanaryCheckFunction(module);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "unreachable canary check was not removed") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.PrologueStore) !=
                 nullptr,
             "unreachable canary check erased the reachable prologue store") &&
         expect(hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "unreachable canary check test lost the remaining fail call") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "unreachable canary check test lost the FS_OFFSET load") &&
         verifyOk(
             module,
             "module failed verifier after unreachable canary check test");
}

// memcached::FUN_14bd0 shape: the canary epilogue check is matched and
// removed, while the same function reads a user local array with a bounded
// dynamic index (`load (gep (gep %frame, 128), (idx & 7) * 8)`).  The dynamic
// access cannot hit the compile-time canary slot, so the matched prologue
// store and its FS_OFFSET load must still be erased.  A reachable independent
// `__stack_chk_fail` branch keeps `hasStackCheckFail == true` so
// eraseOrphanPrologueCanaryStores cannot mask canSafelyEraseSavedCanaryStore.
bool testMatchedCanaryStoreErasedWithDynamicLocalArrayRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-matched-dynamic-array", context);
  attachTestAbi(module);
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *sideCond = new llvm::GlobalVariable(
      module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "matched_dynamic_array.side_cond");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "matched_dynamic_array_sink");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "matched_canary_dynamic_local_array", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *successExit =
      llvm::BasicBlock::Create(context, "success.exit", function);
  llvm::BasicBlock *extraFail =
      llvm::BasicBlock::Create(context, "extra.fail", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 1024), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 968, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  llvm::WeakTrackingVH prologueStoreHandle(prologueStore);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, slot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  llvm::Value *localArray =
      builder.CreateConstGEP1_64(i8Type, frame, 128, "local.array");
  llvm::Value *boundedIndex = builder.CreateAnd(
      function->getArg(0), builder.getInt64(7), "local.array.index");
  llvm::Value *indexOffset = builder.CreateMul(
      builder.getInt64(8), boundedIndex, "local.array.index.offset");
  llvm::Value *dynamicPointer =
      builder.CreateGEP(i8Type, localArray, indexOffset, "local.array.ptr");
  llvm::LoadInst *dynamicLoad =
      builder.CreateLoad(i64Type, dynamicPointer, "local.array.load");
  builder.CreateStore(dynamicLoad, sink);
  llvm::LoadInst *extraCond =
      builder.CreateLoad(i1Type, sideCond, "extra.fail.cond");
  builder.CreateCondBr(extraCond, extraFail, successExit);

  builder.SetInsertPoint(successExit);
  builder.CreateRetVoid();

  builder.SetInsertPoint(extraFail);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "matched canary check with dynamic local array read was not "
                "removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(prologueStoreHandle) ==
                    nullptr,
                "dynamic local array read kept the matched prologue canary "
                "store") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "dynamic local array read kept the prologue FS_OFFSET load") &&
         verifyOk(module,
                  "module failed verifier after matched dynamic array test");
}

// vsftpd::FUN_18dc0 shape: the canary epilogue check is matched and removed.
// Other local buffers are truncated into a `notdec.reg.call_out.i16` SSA
// boundary anchor or merged into a PHI passed to an external call; neither
// addresses the canary slot, so the prologue store and FS_OFFSET load must be
// erased.  A reachable independent `__stack_chk_fail` branch keeps
// `hasStackCheckFail == true` so orphan cleanup cannot provide a fallback.
bool testMatchedCanaryStoreErasedWithNotdecRegBoundaryAndPhiEscape() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-matched-notdec-reg", context);
  attachTestAbi(module);
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i16Type = llvm::Type::getInt16Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *sideCond = new llvm::GlobalVariable(
      module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "matched_notdec_reg.side_cond");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  auto *externalType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::Function *external = llvm::Function::Create(
      externalType, llvm::GlobalValue::ExternalLinkage,
      "matched_notdec_reg_external_i64", module);
  auto *callOutType = llvm::FunctionType::get(
      i16Type, {ptrType, i64Type, i16Type, i64Type}, false);
  llvm::Function *callOut = llvm::Function::Create(
      callOutType, llvm::GlobalValue::ExternalLinkage,
      "notdec.reg.call_out.i16", module);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "matched_canary_notdec_reg_boundary", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "escape.left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "escape.right", function);
  llvm::BasicBlock *join =
      llvm::BasicBlock::Create(context, "escape.join", function);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "escape.exit", function);
  llvm::BasicBlock *extraFailBlock =
      llvm::BasicBlock::Create(context, "extra.fail", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 512), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 184, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  llvm::WeakTrackingVH prologueStoreHandle(prologueStore);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, slot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  llvm::Value *buf32 =
      builder.CreateConstGEP1_64(i8Type, frame, 32, "local.buf32");
  llvm::Value *buf32Int =
      builder.CreatePtrToInt(buf32, i64Type, "local.buf32.int");
  llvm::Value *narrowBuf32 =
      builder.CreateTrunc(buf32Int, i16Type, "local.buf32.i16");
  builder.CreateCall(callOutType, callOut,
                     {fsOffset, llvm::ConstantInt::get(i64Type, 0),
                      narrowBuf32, llvm::ConstantInt::get(i64Type, 1)});
  llvm::LoadInst *cond =
      builder.CreateLoad(i1Type, sideCond, "side.cond");
  builder.CreateCondBr(cond, left, right);

  builder.SetInsertPoint(left);
  llvm::Value *buf48 =
      builder.CreateConstGEP1_64(i8Type, frame, 48, "local.buf48");
  llvm::Value *buf48Int =
      builder.CreatePtrToInt(buf48, i64Type, "local.buf48.int");
  builder.CreateBr(join);

  builder.SetInsertPoint(right);
  llvm::Value *buf64 =
      builder.CreateConstGEP1_64(i8Type, frame, 64, "local.buf64");
  llvm::Value *buf64Int =
      builder.CreatePtrToInt(buf64, i64Type, "local.buf64.int");
  builder.CreateBr(join);

  builder.SetInsertPoint(join);
  llvm::PHINode *addressPhi =
      builder.CreatePHI(i64Type, 2, "local.buf.phi");
  addressPhi->addIncoming(buf48Int, left);
  addressPhi->addIncoming(buf64Int, right);
  builder.CreateCall(externalType, external, {addressPhi});
  llvm::LoadInst *extraCond =
      builder.CreateLoad(i1Type, sideCond, "extra.fail.cond");
  builder.CreateCondBr(extraCond, extraFailBlock, exitBlock);

  builder.SetInsertPoint(exitBlock);
  builder.CreateRetVoid();

  builder.SetInsertPoint(extraFailBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "matched canary check with notdec.reg boundary and PHI escape "
                "was not removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(prologueStoreHandle) ==
                    nullptr,
                "notdec.reg boundary/PHI escape kept the matched prologue "
                "canary store") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "notdec.reg boundary/PHI escape kept the prologue FS_OFFSET "
                "load") &&
         verifyOk(
             module,
             "module failed verifier after matched notdec.reg boundary test");
}

// Guardrails for matched canary stores: an active load through a PHI or
// SelectInst that can resolve to the canary slot must still keep the prologue
// store and its FS_OFFSET load.
bool testMatchedCanaryStoreKeepsExplicitSlotLoadReaders() {
  auto runCase = [](bool useSelect, const char *moduleName,
                    const char *caseLabel) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    attachTestAbi(module);
    llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
    llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    llvm::Type *ptrType = llvm::PointerType::get(context, 0);
    llvm::GlobalVariable *fsOffset =
        createRegisterGlobal(module, "FS_OFFSET");
    auto *sideCond = new llvm::GlobalVariable(
        module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (std::string(caseLabel) + ".side_cond").c_str());
    auto *sink = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (std::string(caseLabel) + ".sink").c_str());
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *failFunction = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
        module);
    auto *functionType = llvm::FunctionType::get(
        llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *function = llvm::Function::Create(
        functionType, llvm::GlobalValue::ExternalLinkage,
        (std::string(caseLabel) + ".function").c_str(), module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *check =
        llvm::BasicBlock::Create(context, "check", function);
    llvm::BasicBlock *success =
        llvm::BasicBlock::Create(context, "success", function);
    llvm::BasicBlock *left =
        llvm::BasicBlock::Create(context, "slot.left", function);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(context, "slot.right", function);
    llvm::BasicBlock *join =
        llvm::BasicBlock::Create(context, "slot.join", function);
    llvm::BasicBlock *failBlock =
        llvm::BasicBlock::Create(context, "fail", function);

    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 512), nullptr, "notdec_stack.native");
    llvm::Value *slot =
        builder.CreateConstGEP1_64(i8Type, frame, 184, "saved.canary.slot");
    llvm::LoadInst *prologueBase =
        loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
    llvm::Value *prologueAddress = builder.CreateAdd(
        prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
    llvm::Value *prologuePointer =
        builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
    llvm::LoadInst *prologueCanary =
        builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
    llvm::StoreInst *prologueStore =
        builder.CreateStore(prologueCanary, slot);
    llvm::WeakTrackingVH prologueStoreHandle(prologueStore);
    builder.CreateBr(check);

    builder.SetInsertPoint(check);
    llvm::LoadInst *savedCanary =
        builder.CreateLoad(i64Type, slot, "saved.canary");
    llvm::LoadInst *checkBase =
        loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
    llvm::Value *checkAddress = builder.CreateAdd(
        checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
    llvm::Value *checkPointer =
        builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
    llvm::LoadInst *checkCanary =
        builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
    builder.CreateCondBr(
        builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"),
        success, failBlock);

    builder.SetInsertPoint(success);
    if (!useSelect) {
      llvm::LoadInst *cond =
          builder.CreateLoad(i1Type, sideCond, "side.cond");
      builder.CreateCondBr(cond, left, right);

      builder.SetInsertPoint(left);
      llvm::Value *canaryPointer =
          builder.CreateConstGEP1_64(i8Type, frame, 184, "slot.reader.canary");
      builder.CreateBr(join);

      builder.SetInsertPoint(right);
      llvm::Value *otherPointer =
          builder.CreateConstGEP1_64(i8Type, frame, 16, "slot.reader.other");
      builder.CreateBr(join);

      builder.SetInsertPoint(join);
      llvm::PHINode *pointerPhi =
          builder.CreatePHI(ptrType, 2, "slot.reader.phi");
      pointerPhi->addIncoming(canaryPointer, left);
      pointerPhi->addIncoming(otherPointer, right);
      llvm::LoadInst *extraLoad =
          builder.CreateLoad(i64Type, pointerPhi, "slot.reader.load");
      builder.CreateStore(extraLoad, sink);
      builder.CreateRetVoid();
    } else {
      llvm::LoadInst *cond =
          builder.CreateLoad(i1Type, sideCond, "side.cond");
      llvm::Value *canaryPointer =
          builder.CreateConstGEP1_64(i8Type, frame, 184, "select.reader.canary");
      llvm::Value *otherPointer =
          builder.CreateConstGEP1_64(i8Type, frame, 16, "select.reader.other");
      llvm::Value *selected = builder.CreateSelect(
          cond, canaryPointer, otherPointer, "select.reader.ptr");
      llvm::LoadInst *extraLoad =
          builder.CreateLoad(i64Type, selected, "select.reader.load");
      builder.CreateStore(extraLoad, sink);
      builder.CreateRetVoid();
    }

    builder.SetInsertPoint(failBlock);
    builder.CreateCall(voidType, failFunction, {});
    builder.CreateUnreachable();

    auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    std::string prefix = std::string(caseLabel) + ": ";
    return expect(summary.CanaryChecksRemoved == 1,
                  (prefix + "matched canary check was not removed").c_str()) &&
           expect(
               llvm::dyn_cast_or_null<llvm::StoreInst>(prologueStoreHandle) !=
                   nullptr,
               (prefix + "prologue canary store was unexpectedly erased")
                   .c_str()) &&
           expect(hasRegisterLoad(*function, "FS_OFFSET"),
                   (prefix + "prologue FS_OFFSET load was unexpectedly erased")
                       .c_str()) &&
           verifyOk(
               module,
               (prefix + "module failed verifier after guardrail test").c_str());
  };
  bool ok = runCase(false, "summary-ssa-canary-matched-phi-reader",
                    "matched_phi_slot_reader");
  ok &= runCase(true, "summary-ssa-canary-matched-select-reader",
                "matched_select_slot_reader");
  return ok;
}

// ffmpeg-libavutil::FUN_83920 / wolfssl::wc_RNG_HealthTest_ex shape:
// GCC/Clang -fstack-protector-strong packs the local array right below the
// canary slot, so the one-past-the-end sentinel `&buf[N]` has exactly the same
// offset as the canary slot.  Storing that sentinel into @RCX, comparing a
// pointer to it, and passing it to an external call are legal uses that never
// dereference the slot through a load; the matched prologue canary store and
// FS_OFFSET load must still be erased.  A reachable independent
// `__stack_chk_fail` branch keeps `hasStackCheckFail == true` so orphan cleanup
// cannot mask the matched-store path.
bool testMatchedCanaryStoreErasedWithOnePastEndSentinelPointer() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-matched-one-past-end-sentinel",
                      context);
  attachTestAbi(module);
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sideCond = new llvm::GlobalVariable(
      module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "one_past_end.side_cond");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "one_past_end_sink");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  auto *externalType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::Function *external = llvm::Function::Create(
      externalType, llvm::GlobalValue::ExternalLinkage,
      "one_past_end_external", module);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "matched_canary_one_past_end_sentinel", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *successExit =
      llvm::BasicBlock::Create(context, "success.exit", function);
  llvm::BasicBlock *extraFail =
      llvm::BasicBlock::Create(context, "extra.fail", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 1024), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 552, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);
  llvm::WeakTrackingVH prologueStoreHandle(prologueStore);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, slot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  llvm::Value *buf =
      builder.CreateConstGEP1_64(i8Type, frame, 488, "local.buf");
  llvm::Value *endInteger =
      builder.CreatePtrToInt(slot, i64Type, "local.buf.end.int");
  storeRegister(builder, rcx, endInteger, "RCX");
  llvm::Value *probeInteger =
      builder.CreatePtrToInt(buf, i64Type, "local.buf.probe.int");
  llvm::Value *atEnd =
      builder.CreateICmpEQ(probeInteger, endInteger, "local.buf.at.end");
  builder.CreateCall(externalType, external, {endInteger});
  llvm::Value *atEndValue =
      builder.CreateZExt(atEnd, i64Type, "local.buf.at.end.zext");
  builder.CreateStore(atEndValue, sink);
  llvm::LoadInst *extraCond =
      builder.CreateLoad(i1Type, sideCond, "extra.fail.cond");
  builder.CreateCondBr(extraCond, extraFail, successExit);

  builder.SetInsertPoint(successExit);
  builder.CreateRetVoid();

  builder.SetInsertPoint(extraFail);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "matched canary check with one-past-end sentinel pointer was "
                "not removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(prologueStoreHandle) ==
                    nullptr,
                "one-past-end sentinel pointer kept the matched prologue "
                "canary store") &&
         expect(!hasRegisterLoad(*function, "FS_OFFSET"),
                "one-past-end sentinel pointer kept the prologue FS_OFFSET "
                "load") &&
         verifyOk(module,
                  "module failed verifier after one-past-end sentinel test");
}

struct StackClashOrphanOptions {
  bool OverlappingLoad = false;
  bool DynamicLocalArrayLoad = false;
  bool DuplicateTlsCanaryLoad = false;
  bool ExtraNativeStackAlloca = false;
  bool ExtraExitPredecessor = false;
  bool MismatchedIntStep = false;
  bool NonDivisible = false;
  bool DirectIntPhiExit = false;
  bool IntegerOnlyProbe = false;
  bool Probe32Bit = false;
  bool WrappedI32CanaryAddress = false;
  bool WrappedI32LoopLoad = false;
  bool WrappedI32LoopCallEscape = false;
  unsigned CanaryAddressSpace = 0;
  bool CanaryAddressSpaceCast = false;
  bool CanaryIntegerCallEscape = false;
  bool MergePhiOverlapLoad = false;
  bool MergePhiCallEscape = false;
  bool LcssaPhiOverlapLoad = false;
  bool UnreachableExit = false;
  bool UseDirectFrameLoad = false;
  int64_t DirectFrameLoadOffset = 0;
  int64_t BoundOffset = 0;
  int64_t CanaryExitOffset = 16368;
  int64_t LiveExitOffset = 0;
  unsigned DeepExitArithmeticDepth = 0;
  bool DeepChainCrossAddressSpace = false;
};

struct StackClashOrphanFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH CanaryStore;
  llvm::WeakTrackingVH LiveLoad;
};

llvm::MDNode *makeCanaryCheckRemovedSlotMetadata(llvm::LLVMContext &context,
                                                 llvm::StringRef frameName,
                                                 int64_t slotOffset) {
  llvm::Metadata *entryOperands[] = {
      llvm::MDString::get(context, "slot"),
      llvm::MDString::get(context, frameName),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
          llvm::Type::getInt64Ty(context), slotOffset))};
  llvm::Metadata *entries[] = {llvm::MDNode::get(context, entryOperands)};
  return llvm::MDNode::get(context, entries);
}

llvm::MDNode *makeCanaryCheckRemovedRawSpMetadata(
    llvm::LLVMContext &context) {
  llvm::Metadata *entryOperands[] = {llvm::MDString::get(context, "raw_sp")};
  llvm::Metadata *entries[] = {llvm::MDNode::get(context, entryOperands)};
  return llvm::MDNode::get(context, entries);
}

bool canaryCheckRemovedMetadataHasSlot(const llvm::MDNode *metadata,
                                       llvm::StringRef frameName,
                                       int64_t slotOffset) {
  if (metadata == nullptr) {
    return false;
  }
  for (unsigned index = 0; index < metadata->getNumOperands(); ++index) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(
        metadata->getOperand(index).get());
    if (entry == nullptr || entry->getNumOperands() != 3) {
      continue;
    }
    auto *tag =
        llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(0).get());
    auto *frame =
        llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(1).get());
    auto *offsetMetadata = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
        entry->getOperand(2).get());
    auto *offset = offsetMetadata == nullptr
                       ? nullptr
                       : llvm::dyn_cast_or_null<llvm::ConstantInt>(
                             offsetMetadata->getValue());
    if (tag != nullptr && frame != nullptr && offset != nullptr &&
        tag->getString() == "slot" && frame->getString() == frameName &&
        offset->getType()->isIntegerTy(64) &&
        offset->getSExtValue() == slotOffset) {
      return true;
    }
  }
  return false;
}

StackClashOrphanFixture createStackClashOrphanCanaryFunction(
    llvm::Module &module, llvm::StringRef name,
    const StackClashOrphanOptions &options = {}) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *probeIntType = options.Probe32Bit ? i32Type : i64Type;
  llvm::Type *indexType = options.Probe32Bit ? i32Type : i64Type;
  llvm::Type *valueType = options.Probe32Bit ? i32Type : i64Type;
  unsigned pointerBytes = options.Probe32Bit ? 4 : 8;
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::PointerType *canaryPtrType =
      llvm::PointerType::get(context, options.CanaryAddressSpace);
  llvm::GlobalVariable *fsOffset = module.getGlobalVariable("FS_OFFSET");
  if (fsOffset == nullptr) {
    fsOffset = createRegisterGlobal(module, "FS_OFFSET", probeIntType, 0,
                                    pointerBytes);
  }
  llvm::GlobalVariable *sink = new llvm::GlobalVariable(
      module, valueType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(name) + ".sink").str());
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "bb_loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "bb_exit", function);
  llvm::BasicBlock *otherPred = nullptr;
  llvm::BasicBlock *merge = nullptr;
  if (options.MergePhiOverlapLoad || options.MergePhiCallEscape) {
    otherPred =
        llvm::BasicBlock::Create(context, "bb_merge_other", function);
    merge = llvm::BasicBlock::Create(context, "bb_merge", function);
  }

  llvm::IRBuilder<> builder(entry);
  llvm::BasicBlock *probePreheader = entry;
  if (options.UnreachableExit) {
    builder.CreateRetVoid();
    probePreheader =
        llvm::BasicBlock::Create(context, "bb_unreachable_pre", function);
    builder.SetInsertPoint(probePreheader);
  }
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 20528), nullptr, "notdec_stack.native");
  if (options.ExtraNativeStackAlloca) {
    llvm::AllocaInst *extraFrame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 8), nullptr, "notdec_stack.native.extra");
    builder.CreateStore(llvm::ConstantInt::get(valueType, 0), extraFrame);
  }
  int64_t initOff = options.NonDivisible ? 20481 : 20480;
  llvm::Value *initPtr = builder.CreateGEP(
      i8Type, frame, llvm::ConstantInt::get(indexType, initOff, true),
      "notdec_stack.native.ptr");
  llvm::Value *initInt = builder.CreatePtrToInt(
      initPtr, probeIntType, "notdec_stack.native.int968");
  llvm::Value *boundInt = nullptr;
  if (options.BoundOffset != 0) {
    llvm::Value *boundPtr = builder.CreateGEP(
        i8Type, frame,
        llvm::ConstantInt::get(indexType, options.BoundOffset, true),
        "notdec_stack.native.bound.ptr");
    boundInt = builder.CreatePtrToInt(
        boundPtr, probeIntType, "notdec_stack.native.bound.int");
  } else {
    boundInt = builder.CreatePtrToInt(
        frame, probeIntType, "notdec_stack.native.int");
  }
  llvm::LoadInst *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
  llvm::Value *tlsAddress = builder.CreateAdd(
      tlsBase, llvm::ConstantInt::get(probeIntType, 40), "tls.canary.addr");
  llvm::Value *tlsPointer =
      builder.CreateIntToPtr(tlsAddress, ptrType, "tls.canary.ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(probeIntType, tlsPointer, "tls.canary");
  if (options.DuplicateTlsCanaryLoad) {
    llvm::LoadInst *secondaryTlsCanary =
        builder.CreateLoad(probeIntType, tlsPointer, "tls.canary.secondary");
    builder.CreateStore(secondaryTlsCanary, sink);
  }
  if (options.MergePhiOverlapLoad || options.MergePhiCallEscape) {
    auto *mergeCondGlobal = new llvm::GlobalVariable(
        module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (llvm::Twine(name) + ".merge_cond").str());
    llvm::Value *mergeCond =
        builder.CreateLoad(i1Type, mergeCondGlobal, "merge.cond");
    builder.CreateCondBr(mergeCond, loop, otherPred);
    llvm::IRBuilder<> otherBuilder(otherPred);
    otherBuilder.CreateBr(merge);
  } else {
    builder.CreateBr(loop);
  }

  if (options.ExtraExitPredecessor) {
    llvm::BasicBlock *otherPred =
        llvm::BasicBlock::Create(context, "bb_other", function);
    llvm::IRBuilder<> otherBuilder(otherPred);
    otherBuilder.CreateBr(exit);
  }

  builder.SetInsertPoint(loop);
  llvm::PHINode *ptrPhi = nullptr;
  if (!options.IntegerOnlyProbe) {
    ptrPhi = builder.CreatePHI(ptrType, 2, "probe.ptr");
  }
  llvm::PHINode *intPhi = builder.CreatePHI(probeIntType, 2, "probe.int");
  llvm::Value *stepPtr = nullptr;
  if (ptrPhi != nullptr) {
    stepPtr = builder.CreateGEP(
        i8Type, ptrPhi, llvm::ConstantInt::get(indexType, -4096, true),
        "probe.ptr.step");
  }
  llvm::Value *lcssaLoopSlot = nullptr;
  if (options.LcssaPhiOverlapLoad) {
    llvm::Value *slotInt = builder.CreateAdd(
        intPhi,
        llvm::ConstantInt::get(probeIntType, options.CanaryExitOffset, true),
        "lcssa.slot.int");
    lcssaLoopSlot = builder.CreateIntToPtr(slotInt, canaryPtrType,
                                           "lcssa.slot.ptr");
  }
  int64_t intStep = options.MismatchedIntStep ? -2048 : -4096;
  llvm::Value *nextInt = builder.CreateAdd(
      intPhi, llvm::ConstantInt::get(probeIntType, intStep, true),
      "probe.int.step");
  llvm::Value *probeCompareValue =
      options.DirectIntPhiExit ? static_cast<llvm::Value *>(intPhi) : nextInt;
  llvm::Value *done =
      builder.CreateICmpEQ(probeCompareValue, boundInt, "probe.done");
  builder.CreateCondBr(done, exit, loop);
  if (ptrPhi != nullptr) {
    ptrPhi->addIncoming(initPtr, probePreheader);
    ptrPhi->addIncoming(stepPtr, loop);
  }
  intPhi->addIncoming(initInt, probePreheader);
  intPhi->addIncoming(nextInt, loop);

  builder.SetInsertPoint(exit);
  llvm::PHINode *lcssaPhi = nullptr;
  if (options.LcssaPhiOverlapLoad) {
    lcssaPhi = builder.CreatePHI(canaryPtrType, 1, "lcssa.slot.phi");
    lcssaPhi->addIncoming(lcssaLoopSlot, loop);
  }
  llvm::Value *canarySlot = nullptr;
  if (options.LcssaPhiOverlapLoad) {
    canarySlot = lcssaLoopSlot;
  } else if (options.IntegerOnlyProbe) {
    llvm::Value *canaryInt = builder.CreateAdd(
        intPhi,
        llvm::ConstantInt::get(probeIntType, options.CanaryExitOffset, true),
        "canary.slot.int");
    if (options.WrappedI32CanaryAddress) {
      for (unsigned i = 0; i < 4; ++i) {
        canaryInt = builder.CreateAdd(
            canaryInt, llvm::ConstantInt::get(i32Type, 0x40000000U),
            "canary.slot.wrap");
      }
    }
    if (options.CanaryAddressSpaceCast) {
      llvm::Value *basePointer =
          builder.CreateIntToPtr(canaryInt, ptrType, "canary.slot.ptr");
      canarySlot = builder.CreateAddrSpaceCast(
          basePointer, canaryPtrType, "canary.slot.as.ptr");
    } else {
      canarySlot =
          builder.CreateIntToPtr(canaryInt, canaryPtrType, "canary.slot.ptr");
    }
    if (options.CanaryIntegerCallEscape) {
      llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
          (llvm::Twine(name) + ".escape").str(),
          llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                  {probeIntType}, false));
      builder.CreateCall(escapeSink, {canaryInt});
    }
  } else {
    canarySlot = builder.CreateGEP(
        i8Type, ptrPhi,
        llvm::ConstantInt::get(indexType, options.CanaryExitOffset, true),
        "canary.slot.ptr");
  }
  llvm::StoreInst *canaryStore = builder.CreateStore(tlsCanary, canarySlot);
  if (options.WrappedI32LoopCallEscape) {
    llvm::Value *escapedInt = builder.CreateAdd(
        intPhi,
        llvm::ConstantInt::get(probeIntType, options.CanaryExitOffset, true),
        "wrapped.escape.slot.int");
    for (unsigned i = 0; i < 4; ++i) {
      escapedInt = builder.CreateAdd(
          escapedInt, llvm::ConstantInt::get(i32Type, 0x40000000U),
          "wrapped.escape.slot.wrap");
    }
    llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
        (llvm::Twine(name) + ".wrapped.escape").str(),
        llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                {probeIntType}, false));
    builder.CreateCall(escapeSink, {escapedInt});
  }
  llvm::LoadInst *liveLoad = nullptr;
  if (options.LcssaPhiOverlapLoad) {
    liveLoad = builder.CreateLoad(valueType, lcssaPhi, "lcssa.overlap.load");
    builder.CreateStore(liveLoad, sink);
    builder.CreateRetVoid();
  } else if (options.MergePhiCallEscape) {
    builder.CreateBr(merge);
    builder.SetInsertPoint(merge);
    llvm::PHINode *mergePhi =
        builder.CreatePHI(canarySlot->getType(), 2, "merge.slot.phi");
    mergePhi->addIncoming(canarySlot, exit);
    mergePhi->addIncoming(
        llvm::ConstantPointerNull::get(
            llvm::cast<llvm::PointerType>(canarySlot->getType())),
        otherPred);
    llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
        (llvm::Twine(name) + ".merge.escape").str(),
        llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                {canarySlot->getType()}, false));
    builder.CreateCall(escapeSink, {mergePhi});
    builder.CreateRetVoid();
  } else if (options.MergePhiOverlapLoad) {
    builder.CreateBr(merge);
    builder.SetInsertPoint(merge);
    llvm::PHINode *mergePhi =
        builder.CreatePHI(canarySlot->getType(), 2, "merge.slot.phi");
    mergePhi->addIncoming(canarySlot, exit);
    mergePhi->addIncoming(
        llvm::ConstantPointerNull::get(
            llvm::cast<llvm::PointerType>(canarySlot->getType())),
        otherPred);
    liveLoad = builder.CreateLoad(valueType, mergePhi, "merge.overlap.load");
    builder.CreateStore(liveLoad, sink);
    builder.CreateRetVoid();
  } else {
    if (options.WrappedI32LoopLoad) {
      llvm::Value *wrappedLiveInt = builder.CreateAdd(
          intPhi,
          llvm::ConstantInt::get(probeIntType, options.CanaryExitOffset, true),
          "wrapped.live.slot.int");
      for (unsigned i = 0; i < 4; ++i) {
        wrappedLiveInt = builder.CreateAdd(
            wrappedLiveInt, llvm::ConstantInt::get(i32Type, 0x40000000U),
            "wrapped.live.slot.wrap");
      }
      llvm::Value *wrappedLiveSlot = builder.CreateIntToPtr(
          wrappedLiveInt, canaryPtrType, "wrapped.live.slot.ptr");
      liveLoad = builder.CreateLoad(valueType, wrappedLiveSlot,
                                    "wrapped.live.load");
    } else if (options.DynamicLocalArrayLoad) {
      if (options.DeepExitArithmeticDepth > 0) {
        llvm::Value *dynamicIndex = intPhi;
        if (options.DeepChainCrossAddressSpace) {
          llvm::Value *as1Frame = builder.CreateAddrSpaceCast(
              frame, llvm::PointerType::get(context, 1),
              "deep.frame.as1");
          llvm::Value *as1Int = builder.CreatePtrToInt(
              as1Frame, valueType, "deep.frame.as1.int");
          dynamicIndex = builder.CreateXor(dynamicIndex, as1Int,
                                           "deep.cross.as.index");
        }
        for (unsigned i = 0; i < options.DeepExitArithmeticDepth; ++i) {
          switch (i % 3) {
          case 0:
            dynamicIndex = builder.CreateAdd(
                dynamicIndex, llvm::ConstantInt::get(valueType, i + 1),
                "deep.index.add");
            break;
          case 1:
            dynamicIndex = builder.CreateXor(
                dynamicIndex,
                llvm::ConstantInt::get(
                    valueType, ((i + 1) * 0x9e3779b1ULL) & 0xffffffffULL),
                "deep.index.xor");
            break;
          default:
            dynamicIndex = builder.CreateShl(
                dynamicIndex, llvm::ConstantInt::get(valueType, 1),
                "deep.index.shl");
            break;
          }
        }
        llvm::Value *dynamicSlot = builder.CreateIntToPtr(
            dynamicIndex, canaryPtrType, "deep.dynamic.frame.ptr");
        liveLoad = builder.CreateLoad(valueType, dynamicSlot,
                                      "deep.dynamic.load");
      } else {
        auto *dynamicIndexGlobal = new llvm::GlobalVariable(
            module, valueType, false, llvm::GlobalValue::ExternalLinkage,
            nullptr, (llvm::Twine(name) + ".dynamic_index").str());
        llvm::Value *dynamicIndex =
            builder.CreateLoad(valueType, dynamicIndexGlobal, "dynamic.index");
        llvm::Value *dynamicSlot = builder.CreateGEP(
            i8Type, frame, dynamicIndex, "dynamic.frame.ptr");
        liveLoad = builder.CreateLoad(valueType, dynamicSlot, "dynamic.load");
      }
    } else if (options.UseDirectFrameLoad) {
      llvm::Value *liveSlot = builder.CreateGEP(
          i8Type, frame,
          llvm::ConstantInt::get(indexType, options.DirectFrameLoadOffset,
                                 true),
          "live.frame.slot.ptr");
      liveLoad = builder.CreateLoad(valueType, liveSlot, "live.load");
    } else if (options.OverlappingLoad) {
      llvm::Value *overlapSlot = nullptr;
      if (options.IntegerOnlyProbe) {
        llvm::Value *overlapInt = builder.CreateAdd(
            intPhi,
            llvm::ConstantInt::get(probeIntType, options.CanaryExitOffset,
                                   true),
            "overlap.slot.int");
        overlapSlot = builder.CreateIntToPtr(
            overlapInt, canaryPtrType, "overlap.slot.ptr");
      } else {
        overlapSlot = builder.CreateGEP(
            i8Type, ptrPhi,
            llvm::ConstantInt::get(indexType, options.CanaryExitOffset, true),
            "overlap.slot.ptr");
      }
      liveLoad = builder.CreateLoad(valueType, overlapSlot, "overlap.load");
    } else {
      llvm::Value *liveSlot = nullptr;
      if (options.IntegerOnlyProbe) {
        llvm::Value *liveInt = builder.CreateAdd(
            intPhi,
            llvm::ConstantInt::get(probeIntType, options.LiveExitOffset, true),
            "live.slot.int");
        liveSlot = builder.CreateIntToPtr(liveInt, canaryPtrType,
                                          "live.slot.ptr");
      } else {
        liveSlot = builder.CreateGEP(
            i8Type, ptrPhi,
            llvm::ConstantInt::get(indexType, options.LiveExitOffset, true),
            "live.slot.ptr");
      }
      liveLoad = builder.CreateLoad(valueType, liveSlot, "live.load");
    }
    builder.CreateStore(liveLoad, sink);
    builder.CreateRetVoid();
  }

  StackClashOrphanFixture fixture;
  fixture.Function = function;
  fixture.CanaryStore = llvm::WeakTrackingVH(canaryStore);
  fixture.LiveLoad = llvm::WeakTrackingVH(liveLoad);
  return fixture;
}

bool testStackClashLoopExitOrphanCanaryStoreIsErased() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-orphan-canary", context);
  attachTestAbi(module);
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_orphan_canary");

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) ==
                    nullptr,
                "stack-clash loop-exit orphan canary store was kept") &&
         expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "stack-clash loop-exit orphan canary kept its FS_OFFSET load") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                    nullptr,
                "stack-clash cleanup removed the non-overlapping frame load") &&
         verifyOk(module,
                  "module failed verifier after stack-clash orphan cleanup");
}

bool testStackClashLoopUnreachableExitKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-unreachable-exit", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.UnreachableExit = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_unreachable_exit_canary", options);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) !=
                    nullptr,
                "unreachable stack-clash exit erased the orphan canary store") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "unreachable stack-clash exit lost the FS_OFFSET load") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                    nullptr,
                "unreachable stack-clash exit removed its live frame load") &&
         verifyOk(
             module,
             "module failed verifier after unreachable stack-clash exit test");
}

bool testStackClashLoopExitOverlappingLoadKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-orphan-overlap", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.OverlappingLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_orphan_overlap", options);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) !=
                    nullptr,
                "overlapping exit-block load erased the canary store") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "overlapping exit-block load lost the FS_OFFSET load") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                    nullptr,
                "overlapping exit-block load was removed") &&
         verifyOk(module,
                  "module failed verifier after stack-clash overlap test");
}

bool testStackClashLoopExitInvalidShapeKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-orphan-invalid", context);
  attachTestAbi(module);
  StackClashOrphanOptions multiPredOptions;
  multiPredOptions.ExtraExitPredecessor = true;
  StackClashOrphanFixture multiPred = createStackClashOrphanCanaryFunction(
      module, "stack_clash_multi_pred", multiPredOptions);
  StackClashOrphanOptions mismatchOptions;
  mismatchOptions.MismatchedIntStep = true;
  StackClashOrphanFixture mismatch = createStackClashOrphanCanaryFunction(
      module, "stack_clash_step_mismatch", mismatchOptions);
  StackClashOrphanOptions nonDivisibleOptions;
  nonDivisibleOptions.NonDivisible = true;
  StackClashOrphanFixture nonDivisible = createStackClashOrphanCanaryFunction(
      module, "stack_clash_non_divisible", nonDivisibleOptions);

  notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = true;
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(multiPred.CanaryStore) != nullptr,
      "multiple exit predecessors erased the stack-clash canary store");
  ok &= expect(hasRegisterLoad(*multiPred.Function, "FS_OFFSET"),
               "multiple exit predecessors lost the FS_OFFSET load");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(mismatch.CanaryStore) != nullptr,
      "mismatched probe step erased the stack-clash canary store");
  ok &= expect(hasRegisterLoad(*mismatch.Function, "FS_OFFSET"),
               "mismatched probe step lost the FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                   nonDivisible.CanaryStore) != nullptr,
               "non-divisible probe trip count erased the canary store");
  ok &= expect(hasRegisterLoad(*nonDivisible.Function, "FS_OFFSET"),
               "non-divisible probe trip count lost the FS_OFFSET load");
  return ok &&
         verifyOk(module,
                  "module failed verifier after invalid stack-clash shape test");
}

bool testStackClashLoopExitExactOffsetCrossover() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-exact-offset-overlap",
                        context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.UseDirectFrameLoad = true;
    options.DirectFrameLoadOffset = 20464;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_exact_offset_overlap", options);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
        "exact 20464 overlapping frame load erased the canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "exact 20464 overlapping frame load lost the FS_OFFSET load");
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
        "exact 20464 overlapping frame load was removed");
    ok &= verifyOk(
        module,
        "module failed verifier after exact-offset overlap canary test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-exact-offset-adjacent",
                        context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.UseDirectFrameLoad = true;
    options.DirectFrameLoadOffset = 20456;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_exact_offset_adjacent", options);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) == nullptr,
        "20456 non-overlapping frame load kept the canary store");
    ok &= expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "20456 non-overlapping frame load kept the FS_OFFSET load");
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
        "20456 non-overlapping frame load was removed");
    ok &= verifyOk(
        module,
        "module failed verifier after exact-offset non-overlap canary test");
  }
  return ok;
}

bool testStackClashLoopExitDirectIntPhiPathIsResolved() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-direct-phi-overlap", context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.DirectIntPhiExit = true;
    options.BoundOffset = 16384;
    options.CanaryExitOffset = 4080;
    options.UseDirectFrameLoad = true;
    options.DirectFrameLoadOffset = 20464;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_direct_phi_overlap", options);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
        "direct-int-phi exit path erased the overlapping canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "direct-int-phi exit path lost the FS_OFFSET load");
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
        "direct-int-phi exit path removed the frame load");
    ok &= verifyOk(
        module,
        "module failed verifier after direct-int-phi overlap canary test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-direct-phi-adjacent",
                        context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.DirectIntPhiExit = true;
    options.BoundOffset = 16384;
    options.CanaryExitOffset = 4080;
    options.UseDirectFrameLoad = true;
    options.DirectFrameLoadOffset = 20456;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_direct_phi_adjacent", options);

    notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) == nullptr,
        "direct-int-phi exit path kept the non-overlapping canary store");
    ok &= expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "direct-int-phi exit path kept the FS_OFFSET load");
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
        "direct-int-phi exit path removed the non-overlapping frame load");
    ok &= verifyOk(
        module,
        "module failed verifier after direct-int-phi adjacent canary test");
  }
  return ok;
}

// 正例：已确认移除过真实 canary 检查的函数（挂有精确槽身份
// !{!"slot", !"notdec_stack.native", i64 20464} 的临时函数级 metadata）在
// 晚期阶段清理探测循环出口指针上的序言 canary store；精确槽匹配后，同帧
// 动态数组 load 不应再阻断固定帧内 canary 槽的孤儿清理，且计数值递增
// OrphanStoresRemoved。
bool testStackClashLoopExitOrphanCanaryErasedAfterCheckRemovedMetadata() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-orphan-confirmed", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.DynamicLocalArrayLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_orphan_confirmed", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedSlotMetadata(context, "notdec_stack.native",
                                         20464));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "orphan metadata cleanup unexpectedly removed a check");
  ok &= expect(summary.OrphanStoresRemoved == 1,
               "orphan metadata cleanup did not count the removed canary "
               "store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) == nullptr,
      "confirmed check-removed metadata kept the stack-clash canary store");
  ok &= expect(
      !hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
      "confirmed check-removed metadata kept the stack-clash FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "confirmed check-removed cleanup removed the dynamic frame "
               "load");
  return ok &&
         verifyOk(module,
                  "module failed verifier after confirmed orphan canary test");
}

// 正例：!{!"raw_sp"} 相位交接在唯一 confirmed TLS canary load、唯一 store
// user 与唯一 native stack frame alloca 的窄条件下，也可清理探测循环出口
// 上的固定帧内 canary store。
bool testStackClashLoopExitOrphanCanaryErasedWithRawSpMetadata() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-orphan-raw-sp", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.DynamicLocalArrayLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_orphan_raw_sp", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "raw_sp metadata cleanup unexpectedly removed a check");
  ok &= expect(summary.OrphanStoresRemoved == 1,
               "raw_sp metadata cleanup did not count the removed canary "
               "store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) == nullptr,
      "raw_sp metadata kept the stack-clash canary store");
  ok &= expect(
      !hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
      "raw_sp metadata kept the stack-clash FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "raw_sp metadata cleanup removed the dynamic frame load");
  return ok &&
         verifyOk(module,
                  "module failed verifier after raw_sp orphan canary test");
}

// 正例：Stage 002（post-SSA、pre-InstCombine）只剩整数探测循环 intPhi，
// 没有 ptrPhi；序言 canary store 地址为 inttoptr(add(intPhi, 16368))。挂
// !{!"raw_sp"} 相位交接且存在同帧动态数组 load 时，晚期 canary cleanup
// 必须解析出退出偏移 4096 + 16368 = 20464，清除序言 store 与 FS_OFFSET load。
bool testStackClashIntegerIntToPtrOrphanCanaryErased() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-inttoptr-canary", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.DynamicLocalArrayLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_inttoptr_canary", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "inttoptr intPhi cleanup unexpectedly removed a check");
  ok &= expect(summary.OrphanStoresRemoved == 1,
               "inttoptr intPhi cleanup did not count the removed canary "
               "store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) == nullptr,
      "inttoptr intPhi canary store was kept");
  ok &= expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "inttoptr intPhi canary check kept its FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "inttoptr intPhi cleanup removed the dynamic frame load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after inttoptr intPhi canary test");
}

// 负例：同 intPhi + inttoptr 形态，但同槽存在另一条
// inttoptr(add(intPhi, 16368)) 的显式重叠活跃 load。解析器必须恢复退出偏移
// 20464，orphanCanarySlotHasDirectUseOrEscape 识别重叠并保守保留序言 store
// 与 FS_OFFSET load。
bool testStackClashIntegerIntToPtrOverlapLoadKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-inttoptr-overlap", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.OverlappingLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_inttoptr_overlap", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "inttoptr intPhi overlapping load erased the canary store");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "inttoptr intPhi overlapping load reported orphan removal");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "inttoptr intPhi overlapping load lost the FS_OFFSET load");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
      "inttoptr intPhi overlapping load was removed");
  return ok && verifyOk(
                   module,
                   "module failed verifier after inttoptr intPhi overlap test");
}

// 负例（M1）：inttoptr 目标指针位于 addrspace(1)，与 AS0 的
// notdec_stack.native alloca 地址空间不一致；或先 inttoptr 到 AS0 再经
// addrspacecast 转 AS1。探测循环解析必须拒绝跨 AS 地址（不剥离
// addrspacecast），保守保留序言 canary store 与 FS_OFFSET load。
bool testStackClashIntegerProbeCrossAddressSpaceKeepsCanaryStore() {
  auto runCase = [](bool viaAddrSpaceCast, const char *moduleName,
                    const char *description) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    module.setDataLayout("e-p:64:64-p1:64:64");
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.IntegerOnlyProbe = true;
    options.DynamicLocalArrayLoad = true;
    options.CanaryAddressSpace = 1;
    options.CanaryAddressSpaceCast = viaAddrSpaceCast;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, (llvm::Twine(moduleName) + "_fn").str(), options);
    fixture.Function->setMetadata(
        "notdec.canary.check_removed",
        makeCanaryCheckRemovedRawSpMetadata(context));

    auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    bool ok = expect(summary.CanaryChecksRemoved == 0,
                     (std::string(description) +
                      " unexpectedly removed a canary check")
                         .c_str());
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
        (std::string(description) + " erased the canary store").c_str());
    ok &= expect(summary.OrphanStoresRemoved == 0,
                 (std::string(description) + " reported orphan removal")
                     .c_str());
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 (std::string(description) + " lost the FS_OFFSET load")
                     .c_str());
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
        (std::string(description) + " removed the live frame load").c_str());
    return ok && verifyOk(module, (std::string(description) +
                                   " failed module verifier")
                                      .c_str());
  };
  bool ok = runCase(false, "summary-ssa-stack-clash-cross-as-inttoptr",
                    "cross-AS inttoptr probe address");
  ok &= runCase(true, "summary-ssa-stack-clash-cross-as-addrspacecast",
                "cross-AS addrspacecast probe address");
  return ok;
}

// 负例（M2）：32 位 i32 整数探测循环的 canary 地址在 4 次
// add i32 0x40000000 后发生 32 位回绕。累加偏移必须按 32 位有符号范围
// 检查并在越界时拒绝解析，不能按 64 位累积值误删序言 canary store。
bool testStackClashI32WrappedProbeAddressKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-i32-wrap", context);
  module.setDataLayout("e-p:32:32");
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.Probe32Bit = true;
  options.WrappedI32CanaryAddress = true;
  options.UseDirectFrameLoad = true;
  options.DirectFrameLoadOffset = 20464;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_i32_wrap", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "i32 wrapped probe cleanup removed a canary check");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "i32 wrapped probe address reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "i32 wrapped probe address erased the canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "i32 wrapped probe address lost the FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "i32 wrapped probe address removed the live frame load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after i32 wrapped probe test");
}

// 负例（M2 反向保护）：32 位帧中 canary store 位于合法偏移 24，活跃 load
// 通过 `inttoptr(add(ptrtoint(gep %frame, 24), 4 * 0x40000000))` 回绕到同
// 一槽位。resolveFrameConstantOffset 必须拒绝 32 位越界偏移，反向保护点也
// 必须保守判为重叠，绝不能把回绕后的地址当成不重叠而误删 store。
bool testOrphanCanaryI32WrappedPointerLoadKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-orphan-canary-i32-wrap-pointer", context);
  module.setDataLayout("e-p:32:32");
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset =
      createRegisterGlobal(module, "FS_OFFSET", i32Type, 0, 4);
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "orphan_canary_i32_wrap_sink");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "orphan_canary_i32_wrap_func", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
  llvm::Value *tlsAddress = builder.CreateAdd(
      tlsBase, llvm::ConstantInt::get(i32Type, 40), "tls.canary.addr");
  llvm::Value *tlsPointer =
      builder.CreateIntToPtr(tlsAddress, ptrType, "tls.canary.ptr");
  llvm::LoadInst *canary =
      builder.CreateLoad(i32Type, tlsPointer, "tls.canary");
  llvm::Value *slot = builder.CreateGEP(
      i8Type, frame, llvm::ConstantInt::get(i32Type, 24, true),
      "saved.canary.ptr");
  llvm::StoreInst *canaryStore = builder.CreateStore(canary, slot);
  llvm::Value *wrapped =
      builder.CreatePtrToInt(slot, i32Type, "saved.canary.int");
  for (unsigned i = 0; i < 4; ++i) {
    wrapped = builder.CreateAdd(
        wrapped, llvm::ConstantInt::get(i32Type, 0x40000000U),
        "saved.canary.wrap");
  }
  llvm::Value *wrappedPointer =
      builder.CreateIntToPtr(wrapped, ptrType, "saved.canary.wrap.ptr");
  llvm::LoadInst *liveLoad = builder.CreateLoad(
      i32Type, wrappedPointer, "saved.canary.wrap.load");
  builder.CreateStore(liveLoad, sink);
  builder.CreateRetVoid();
  function->setMetadata("notdec.canary.check_removed",
                        makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.OrphanStoresRemoved == 0,
                   "i32 wrapped pointer load reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(canaryStore) != nullptr,
      "i32 wrapped pointer load erased the canary store");
  ok &= expect(hasRegisterLoad(*function, "FS_OFFSET"),
               "i32 wrapped pointer load lost the FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(liveLoad) != nullptr,
               "i32 wrapped pointer load removed the live load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after i32 wrapped pointer test");
}

// 负例（M3）：整数形式 add(intPhi, 16368) 作为外部调用实参逃逸。
// orphanCanarySlotHasDirectUseOrEscape 必须能解析该整数探测出口地址并
// 识别槽逃逸，保守保留序言 canary store 与 FS_OFFSET load。
bool testStackClashIntegerCallEscapeKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-int-call-escape", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.DynamicLocalArrayLoad = true;
  options.CanaryIntegerCallEscape = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_int_call_escape", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "integer call escape cleanup removed a canary check");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "integer call escape reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "integer call escape erased the canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "integer call escape lost the FS_OFFSET load");
  ok &= expect(hasCallTo(*fixture.Function,
                         "stack_clash_int_call_escape.escape"),
               "integer call escape removed the escape call");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "integer call escape removed the live frame load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after integer call escape test");
}

// 负例（M4）：exitBlock 定义 %slot = inttoptr(add(intPhi, 16368))，经多前驱
// merge 块的 phi [ %slot, %exitBlock ], [ null, %otherPred ] 汇入 load。
// exitBlock 不支配 merge 块，但递归进入 phi 的 exitBlock incoming 时必须
// 以该入边前驱块 terminator 作为上下文，准确检出显式重叠并保留 canary store。
bool testStackClashMergePhiOverlapLoadKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-merge-phi-overlap", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.MergePhiOverlapLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_merge_phi_overlap", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "merge phi overlap cleanup removed a canary check");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "merge phi overlap reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "merge phi overlapping load erased the canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "merge phi overlapping load lost the FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "merge phi overlapping load was removed");
  return ok && verifyOk(
                   module,
                   "module failed verifier after merge phi overlap test");
}

// 负例（M3）：exitBlock 定义 %slotPtr = inttoptr(add(intPhi, 16368))，
// 经多前驱 merge 块的 phi [ %slotPtr, %exitBlock ], [ null, %otherPred ]
// 传给外部调用。valueDirectlyUsesOrEscapesSlot 必须展开 PHI 以识别槽逃逸，
// 保守保留序言 canary store 与 FS_OFFSET load。
bool testStackClashMergePhiCallEscapeKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-merge-phi-call", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.MergePhiCallEscape = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_merge_phi_call", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "merge phi call escape cleanup removed a canary check");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "merge phi call escape reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "merge phi call escape erased the canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "merge phi call escape lost the FS_OFFSET load");
  ok &= expect(
      hasCallTo(*fixture.Function, "stack_clash_merge_phi_call.merge.escape"),
      "merge phi call escape removed the escape call");
  return ok && verifyOk(
                   module,
                   "module failed verifier after merge phi call escape test");
}

// 负例（M4）：loopBlock 定义 %slot = inttoptr(add(intPhi, 16368))，单前驱
// exitBlock 中 %p = phi ptr [ %slot, %loopBlock ] 后 load %p。以 loopBlock
// terminator 为上下文无法解析（exitBlock 不支配 loopBlock），必须回退为以
// LCSSA phi 本身为上下文解析并检出显式重叠，保守保留 canary store。
bool testStackClashLcssaPhiOverlapLoadKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-lcssa-phi", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.LcssaPhiOverlapLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_lcssa_phi", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "lcssa phi overlap cleanup removed a canary check");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "lcssa phi overlap reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "lcssa phi overlapping load erased the canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "lcssa phi overlapping load lost the FS_OFFSET load");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
      "lcssa phi overlapping load was removed");
  return ok && verifyOk(
                   module,
                   "module failed verifier after lcssa phi overlap test");
}

struct MatchedCanaryWrappedLoopFixture {
  llvm::Function *Function = nullptr;
  llvm::WeakTrackingVH CanaryStore;
  llvm::WeakTrackingVH LiveLoad;
};

MatchedCanaryWrappedLoopFixture
createMatchedCanaryWrappedLoopLoadFunction(llvm::Module &module,
                                           llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *fsOffset =
      createRegisterGlobal(module, "FS_OFFSET", i32Type, 0, 4);
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(name) + ".sink").str());
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "bb_loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "bb_exit", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 20528), nullptr, "notdec_stack.native");
  llvm::Value *initPtr = builder.CreateGEP(
      i8Type, frame, llvm::ConstantInt::get(i32Type, 20480, true),
      "notdec_stack.native.ptr");
  llvm::Value *initInt = builder.CreatePtrToInt(
      initPtr, i32Type, "notdec_stack.native.int968");
  llvm::Value *boundInt = builder.CreatePtrToInt(
      frame, i32Type, "notdec_stack.native.int");
  llvm::LoadInst *prologueTlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save", 4);
  llvm::Value *prologueTlsAddress = builder.CreateAdd(
      prologueTlsBase, llvm::ConstantInt::get(i32Type, 40), "tls.save.addr");
  llvm::Value *prologueTlsPointer = builder.CreateIntToPtr(
      prologueTlsAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueTlsCanary = builder.CreateLoad(
      i32Type, prologueTlsPointer, "tls.save.canary");
  llvm::Value *prologueSlot = builder.CreateGEP(
      i8Type, frame, llvm::ConstantInt::get(i32Type, 20464, true),
      "saved.canary.ptr");
  llvm::StoreInst *canaryStore =
      builder.CreateStore(prologueTlsCanary, prologueSlot);
  builder.CreateBr(loop);

  builder.SetInsertPoint(loop);
  llvm::PHINode *intPhi = builder.CreatePHI(i32Type, 2, "probe.int");
  llvm::Value *nextInt = builder.CreateAdd(
      intPhi, llvm::ConstantInt::get(i32Type, -4096, true),
      "probe.int.step");
  llvm::Value *done = builder.CreateICmpEQ(nextInt, boundInt, "probe.done");
  builder.CreateCondBr(done, exit, loop);
  intPhi->addIncoming(initInt, entry);
  intPhi->addIncoming(nextInt, loop);

  builder.SetInsertPoint(exit);
  llvm::Value *canaryInt = builder.CreateAdd(
      intPhi, llvm::ConstantInt::get(i32Type, 16368, true),
      "canary.slot.int");
  llvm::Value *canarySlot = builder.CreateIntToPtr(
      canaryInt, ptrType, "canary.slot.ptr");
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i32Type, canarySlot, "saved.canary");
  llvm::LoadInst *checkTlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check", 4);
  llvm::Value *checkTlsAddress = builder.CreateAdd(
      checkTlsBase, llvm::ConstantInt::get(i32Type, 40), "tls.check.addr");
  llvm::Value *checkTlsPointer = builder.CreateIntToPtr(
      checkTlsAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkTlsCanary = builder.CreateLoad(
      i32Type, checkTlsPointer, "tls.check.canary");
  llvm::Value *wrappedLiveInt = canaryInt;
  for (unsigned i = 0; i < 4; ++i) {
    wrappedLiveInt = builder.CreateAdd(
        wrappedLiveInt, llvm::ConstantInt::get(i32Type, 0x40000000U),
        "wrapped.live.slot.wrap");
  }
  llvm::Value *wrappedLiveSlot = builder.CreateIntToPtr(
      wrappedLiveInt, ptrType, "wrapped.live.slot.ptr");
  llvm::LoadInst *liveLoad = builder.CreateLoad(
      i32Type, wrappedLiveSlot, "wrapped.live.load");
  builder.CreateStore(liveLoad, sink);
  llvm::Value *same =
      builder.CreateICmpEQ(savedCanary, checkTlsCanary, "canary.same");
  builder.CreateCondBr(same, success, failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
  builder.CreateUnreachable();

  MatchedCanaryWrappedLoopFixture fixture;
  fixture.Function = function;
  fixture.CanaryStore = llvm::WeakTrackingVH(canaryStore);
  fixture.LiveLoad = llvm::WeakTrackingVH(liveLoad);
  return fixture;
}

// 负例（Major-2 / Minor #2）：已匹配 canary 检查函数中，序言 canary store
// 位于未回绕的合法固定槽 frame+20464（i32），而活跃读取使用 32 位回绕的
// 探测循环出口派生地址 inttoptr(add(intPhi, 16368) + 4*0x40000000)。
// canSafelyEraseSavedCanaryStore 必须把该回绕 load 判为可能重叠，保守保留
// canary store 与 FS_OFFSET load，且不能删除 live load。
bool testMatchedCanaryStoreKeptByWrappedLoopLoad() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-matched-canary-wrapped-loop", context);
  module.setDataLayout("e-p:32:32");
  attachTestAbi(module);
  MatchedCanaryWrappedLoopFixture fixture =
      createMatchedCanaryWrappedLoopLoadFunction(
          module, "matched_canary_wrapped_loop");

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 1,
                   "matched canary check was not removed");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "matched canary wrapped loop reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "matched canary wrapped loop load erased the canary store");
  ok &= expect(fixture.Function != nullptr &&
                   hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "matched canary wrapped loop load lost the FS_OFFSET load");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) != nullptr,
      "matched canary wrapped loop cleanup removed the live load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after matched wrapped loop test");
}

// 负例（Major-2 / Minor #2）：孤儿序言路径（raw_sp metadata）中，canary
// store 自身槽位合法（frame+20464），活跃 load 使用 32 位回绕的整数探测
// 循环出口地址。eraseOrphanPrologueCanaryStores 的反向保护必须保留 store
// 与 FS_OFFSET load。
bool testStackClashWrappedLoopLoadKeepsOrphanCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-wrapped-loop-load", context);
  module.setDataLayout("e-p:32:32");
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.Probe32Bit = true;
  options.WrappedI32LoopLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_wrapped_loop_load", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "wrapped loop load cleanup removed a canary check");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "wrapped loop load reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "wrapped loop load erased the orphan canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "wrapped loop load lost the FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "wrapped loop load was removed");
  return ok && verifyOk(
                   module,
                   "module failed verifier after wrapped loop load test");
}

// 负例（Major-2）：孤儿序言 raw_sp 路径中，回绕的整数探测循环出口地址作为
// 外部调用实参逃逸。valueDirectlyUsesOrEscapesSlot 的整数反向保护必须识别
// wrapped32 并保留 canary store 与 FS_OFFSET load。
bool testStackClashWrappedLoopCallEscapeKeepsOrphanCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-wrapped-loop-escape", context);
  module.setDataLayout("e-p:32:32");
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.Probe32Bit = true;
  options.WrappedI32LoopCallEscape = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_wrapped_loop_escape", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "wrapped loop escape cleanup removed a canary check");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "wrapped loop escape reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "wrapped loop escape erased the orphan canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "wrapped loop escape lost the FS_OFFSET load");
  ok &= expect(
      hasCallTo(*fixture.Function,
                "stack_clash_wrapped_loop_escape.wrapped.escape"),
      "wrapped loop escape call was removed");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "wrapped loop escape removed the live frame load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after wrapped loop escape test");
}

// 负例（Major-3）：32 位 EBP/RSP 偏移累加回绕（EBP+3*0xC0000000,
// RSP+4*0x40000000）指向的 load 不能经 loadIsSavedCanarySlot 快速路径被
// 误判为 saved canary 槽；eraseStackCanaryChecks 必须保留 canary 检查、
// __stack_chk_fail 调用与 FS_OFFSET load。
bool testI32WrappedRegisterOffsetLoadKeepsCanaryCheck() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i32-wrapped-register-canary", context);
  module.setDataLayout("e-p:32:32");
  attachTestAbi(module);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(
      module, "FS_OFFSET", i32Type, 0, 4);
  llvm::GlobalVariable *ebp = createRegisterGlobal(
      module, "EBP", i32Type, 0, 4);
  llvm::GlobalVariable *rsp = createRegisterGlobal(
      module, "RSP", i32Type, 0, 4);
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);

  struct WrappedRegisterCase {
    llvm::Function *Function = nullptr;
    llvm::WeakTrackingVH SavedLoad;
  };
  auto build = [&](llvm::StringRef name,
                   llvm::GlobalVariable *regGlobal,
                   llvm::StringRef regName, llvm::ArrayRef<uint32_t> constants) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *success =
        llvm::BasicBlock::Create(context, "success", function);
    llvm::BasicBlock *failBlock =
        llvm::BasicBlock::Create(context, "fail", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *base =
        loadRegister(builder, regGlobal, regName.str(),
                     (regName + ".base").str(), 4);
    llvm::Value *wrapped = base;
    for (uint32_t constant : constants) {
      wrapped = builder.CreateAdd(
          wrapped, llvm::ConstantInt::get(i32Type, constant),
          "wrapped.reg.offset");
    }
    llvm::Value *wrappedPtr = builder.CreateIntToPtr(
        wrapped, ptrType, "wrapped.reg.ptr");
    llvm::LoadInst *savedLoad = builder.CreateLoad(
        i32Type, wrappedPtr, "wrapped.reg.load");
    llvm::LoadInst *tlsBase =
        loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base", 4);
    llvm::Value *tlsAddress = builder.CreateAdd(
        tlsBase, llvm::ConstantInt::get(i32Type, 40), "tls.canary.addr");
    llvm::Value *tlsPointer = builder.CreateIntToPtr(
        tlsAddress, ptrType, "tls.canary.ptr");
    llvm::LoadInst *tlsCanary = builder.CreateLoad(
        i32Type, tlsPointer, "tls.canary");
    llvm::Value *same =
        builder.CreateICmpEQ(savedLoad, tlsCanary, "canary.same");
    builder.CreateCondBr(same, success, failBlock);
    builder.SetInsertPoint(success);
    builder.CreateRetVoid();
    builder.SetInsertPoint(failBlock);
    builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
    builder.CreateUnreachable();
    return WrappedRegisterCase{function, llvm::WeakTrackingVH(savedLoad)};
  };
  WrappedRegisterCase ebpCase = build(
      "wrapped_ebp_canary_check", ebp, "EBP", {0xC0000000U, 0xC0000000U,
                                               0xC0000000U});
  WrappedRegisterCase rspCase = build(
      "wrapped_rsp_canary_check", rsp, "RSP", {0x40000000U, 0x40000000U,
                                               0x40000000U, 0x40000000U});

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 0,
                   "i32 wrapped register offsets removed a canary check");
  for (WrappedRegisterCase *testCase : {&ebpCase, &rspCase}) {
    ok &= expect(
        testCase->Function != nullptr &&
            hasCallTo(*testCase->Function, "__stack_chk_fail"),
        "i32 wrapped register offset removed the fail call");
    ok &= expect(testCase->Function != nullptr &&
                     hasRegisterLoad(*testCase->Function, "FS_OFFSET"),
                 "i32 wrapped register offset lost the FS_OFFSET load");
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(testCase->SavedLoad) != nullptr,
        "i32 wrapped register offset load was removed");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after i32 wrapped register test");
}

// 负例（Major-A / Minor #1）：64 位 matched canary 路径中，序言 canary store
// 位于 %frame + 24，活跃 load 通过 66 层非零常量 GEP 链（总偏移仍为 +24）
// 读取同一槽位。GEP 链超过值表达式深度上限，resolveFrameConstantOffset
// 无法给出证明；pointerDerivesFromAlloca 在节点预算超限时必须 fail-closed
// 返回 true，使 canSafelyEraseSavedCanaryStore 保守保留 canary store 与
// FS_OFFSET load。
bool testMatchedCanaryStoreKeptByDeepGepChainActiveLoad() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-matched-canary-deep-gep-chain", context);
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset =
      createRegisterGlobal(module, "FS_OFFSET");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "deep_gep_chain_sink");
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "matched_canary_deep_gep_chain", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *slot =
      builder.CreateConstGEP1_64(i8Type, frame, 24, "saved.canary.slot");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.save");
  llvm::Value *prologueAddress = builder.CreateAdd(
      prologueBase, llvm::ConstantInt::get(i64Type, 40), "tls.save.addr");
  llvm::Value *prologuePointer =
      builder.CreateIntToPtr(prologueAddress, ptrType, "tls.save.ptr");
  llvm::LoadInst *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls.save.canary");
  llvm::StoreInst *prologueStore =
      builder.CreateStore(prologueCanary, slot);

  // 65 * (-1) + 89 == +24, with 66 nonzero constant GEPs in the chain.
  llvm::Value *chained = frame;
  for (unsigned index = 0; index < 66; ++index) {
    int64_t delta = index == 65 ? 89 : -1;
    chained = builder.CreateGEP(
        i8Type, chained, llvm::ConstantInt::get(i64Type, delta),
        "deep.gep");
  }
  llvm::LoadInst *deepLoad =
      builder.CreateLoad(i64Type, chained, "deep.gep.load");
  builder.CreateStore(deepLoad, sink);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, slot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base.check");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "tls.check.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "tls.check.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "tls.check.canary");
  builder.CreateCondBr(
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same"), success,
      failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
  builder.CreateUnreachable();

  llvm::WeakTrackingVH prologueStoreHandle(prologueStore);
  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "deep GEP chain matched canary check was not removed") &&
         expect(summary.OrphanStoresRemoved == 0,
                "deep GEP chain reported orphan canary removal") &&
         expect(
             llvm::dyn_cast_or_null<llvm::StoreInst>(prologueStoreHandle) !=
                 nullptr,
             "deep GEP chain active load erased the matched canary store") &&
         expect(hasRegisterLoad(*function, "FS_OFFSET"),
                "deep GEP chain active load lost the prologue FS_OFFSET "
                "load") &&
         expect(hasCallTo(*function, "__stack_chk_fail") == false,
                "deep GEP chain matched check kept the fail call") &&
         verifyOk(module,
                  "module failed verifier after deep GEP chain canary test");
}

// 负例（Major-B）：32 位模块中 saved canary load 的地址经
// gep %frame, 0x7fffffff -> gep 0x7fffffff -> ptrtoint -> and -1 -> inttoptr
// 回绕包装。该地址无法由精确帧偏移证明，loadIsSavedCanarySlot 必须拒绝
// stackAlloca 快速路径，eraseStackCanaryChecks 保留检查与 __stack_chk_fail。
bool testI32WrappedAndIntToPtrLoadKeepsCanaryCheck() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-i32-wrapped-and-canary", context);
  module.setDataLayout("e-p:32:32");
  attachI386TestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset =
      createRegisterGlobal(module, "FS_OFFSET", i32Type, 0, 4);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "i32_wrapped_and_canary_check", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *firstGep = builder.CreateGEP(
      i8Type, frame, llvm::ConstantInt::get(i32Type, 0x7fffffff),
      "wrapped.gep1");
  llvm::Value *secondGep = builder.CreateGEP(
      i8Type, firstGep, llvm::ConstantInt::get(i32Type, 0x7fffffff),
      "wrapped.gep2");
  llvm::Value *addressInt =
      builder.CreatePtrToInt(secondGep, i32Type, "wrapped.ptrtoint");
  llvm::Value *masked = builder.CreateAnd(
      addressInt, llvm::ConstantInt::getSigned(i32Type, -1), "wrapped.and");
  llvm::Value *savedPointer =
      builder.CreateIntToPtr(masked, ptrType, "wrapped.inttoptr");
  llvm::LoadInst *savedLoad = builder.CreateLoad(
      i32Type, savedPointer, "wrapped.saved.canary");
  llvm::LoadInst *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base", 4);
  llvm::Value *tlsAddress = builder.CreateAdd(
      tlsBase, llvm::ConstantInt::get(i32Type, 40), "tls.canary.addr");
  llvm::Value *tlsPointer =
      builder.CreateIntToPtr(tlsAddress, ptrType, "tls.canary.ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(i32Type, tlsPointer, "tls.canary");
  llvm::Value *same =
      builder.CreateICmpEQ(savedLoad, tlsCanary, "canary.same");
  builder.CreateCondBr(same, success, failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(failFunction->getFunctionType(), failFunction, {});
  builder.CreateUnreachable();

  llvm::WeakTrackingVH savedLoadHandle(savedLoad);
  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 0,
                "i32 wrapped And/IntToPtr canary check was removed") &&
         expect(hasCallTo(*function, "__stack_chk_fail"),
                "i32 wrapped And/IntToPtr canary check lost the fail call") &&
         expect(hasRegisterLoad(*function, "FS_OFFSET"),
                "i32 wrapped And/IntToPtr canary check lost the FS_OFFSET "
                "load") &&
         expect(
             llvm::dyn_cast_or_null<llvm::LoadInst>(savedLoadHandle) != nullptr,
             "i32 wrapped And/IntToPtr saved canary load was removed") &&
         verifyOk(
             module,
             "module failed verifier after i32 wrapped And/IntToPtr test");
}

// 负例：同样的探测循环出口指针 + 同帧动态数组 load，但未挂
// !notdec.canary.check_removed 时仍走保守动态重叠扫描，序言 canary store
// 与 FS_OFFSET load 必须保留。
bool testStackClashLoopExitDynamicLoadKeepsOrphanCanaryWithoutMetadata() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-orphan-unconfirmed", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.DynamicLocalArrayLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_orphan_unconfirmed", options);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "dynamic frame load without metadata erased the canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "dynamic frame load without metadata lost its FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "dynamic frame load without metadata was removed");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "dynamic frame load without metadata reported orphan removal");
  return ok && verifyOk(
                   module,
                   "module failed verifier after unconfirmed orphan test");
}

// 负例：精确槽记录与实际序言 store 槽偏移不匹配（记录 20456，实际槽为
// 20464）时，metadata 不构成该槽的身份证明，面对动态局部数组 load 必须回退
// 保守路径并保留序言 canary store 与 FS_OFFSET load。
bool testStackClashLoopExitSlotMetadataOffsetMismatchKeepsOrphanCanary() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-slot-offset-mismatch", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.DynamicLocalArrayLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_slot_offset_mismatch", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedSlotMetadata(context, "notdec_stack.native",
                                         20456));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "mismatched slot metadata erased the stack-clash canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "mismatched slot metadata lost its FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "mismatched slot metadata removed the dynamic frame load");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "mismatched slot metadata reported an orphan removal");
  return ok && verifyOk(
                   module,
                   "module failed verifier after slot-offset mismatch test");
}

// 负例：!{!"raw_sp"} 相位交接要求唯一 confirmed TLS canary load、唯一 store
// user 与唯一 native stack frame alloca。函数存在 2 个 confirmed TLS canary
// load，或存在 2 个 native stack frame alloca 时，面对动态局部数组 load 均
// 必须保守保留序言 canary store。
bool testStackClashLoopExitRawSpMetadataMultipleCandidatesKeepsOrphanCanary() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-raw-sp-multi-tls", context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.DynamicLocalArrayLoad = true;
    options.DuplicateTlsCanaryLoad = true;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_raw_sp_multi_tls", options);
    fixture.Function->setMetadata(
        "notdec.canary.check_removed",
        makeCanaryCheckRemovedRawSpMetadata(context));

    auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
        "raw_sp metadata with two confirmed TLS loads erased the canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "raw_sp metadata with two confirmed TLS loads lost its "
                 "FS_OFFSET load");
    ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                     nullptr,
                 "raw_sp metadata with two confirmed TLS loads removed the "
                 "dynamic frame load");
    ok &= expect(summary.OrphanStoresRemoved == 0,
                 "raw_sp metadata with two confirmed TLS loads reported an "
                 "orphan removal");
    ok &= verifyOk(
        module,
        "module failed verifier after raw_sp multiple-TLS canary test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-raw-sp-multi-frame", context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.DynamicLocalArrayLoad = true;
    options.ExtraNativeStackAlloca = true;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_raw_sp_multi_frame", options);
    fixture.Function->setMetadata(
        "notdec.canary.check_removed",
        makeCanaryCheckRemovedRawSpMetadata(context));

    auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
        "raw_sp metadata with two native frame allocas erased the canary store");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "raw_sp metadata with two native frame allocas lost its "
                 "FS_OFFSET load");
    ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                     nullptr,
                 "raw_sp metadata with two native frame allocas removed the "
                 "dynamic frame load");
    ok &= expect(summary.OrphanStoresRemoved == 0,
                 "raw_sp metadata with two native frame allocas reported an "
                 "orphan removal");
    ok &= verifyOk(
        module,
        "module failed verifier after raw_sp multiple-frame canary test");
  }
  return ok;
}

// 负例：!notdec.canary.check_removed 为空节点 !{}（既无精确槽记录也无
// raw_sp 标记）不提供槽身份证明；面对动态局部数组 load 必须走保守路径并
// 保留序言 canary store 与 FS_OFFSET load。
bool testStackClashLoopExitEmptyMetadataKeepsOrphanCanary() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-empty-metadata", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.DynamicLocalArrayLoad = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "stack_clash_empty_metadata", options);
  fixture.Function->setMetadata("notdec.canary.check_removed",
                                llvm::MDNode::get(context, {}));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "empty metadata erased the stack-clash canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "empty metadata lost its FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "empty metadata removed the dynamic frame load");
  ok &= expect(summary.OrphanStoresRemoved == 0,
               "empty metadata reported an orphan removal");
  return ok && verifyOk(
                   module,
                   "module failed verifier after empty-metadata orphan test");
}

// 负例：即使挂了 !notdec.canary.check_removed，显式重叠 load 仍是真实读者；
// 函数仍含 __stack_chk_fail 时也不能走已确认清理快路径。
bool testStackClashLoopExitMetadataRespectsOverlapAndFailCall() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-metadata-overlap", context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.UseDirectFrameLoad = true;
    options.DirectFrameLoadOffset = 20464;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_metadata_overlap", options);
    fixture.Function->setMetadata(
        "notdec.canary.check_removed",
        makeCanaryCheckRemovedSlotMetadata(context, "notdec_stack.native",
                                           20464));

    auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
        "explicit overlapping load was ignored under check-removed metadata");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "explicit overlapping load lost its FS_OFFSET load");
    ok &= expect(summary.OrphanStoresRemoved == 0,
                 "explicit overlapping load counted an orphan removal");
    ok &= verifyOk(
        module, "module failed verifier after metadata overlap guard test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("summary-ssa-stack-clash-metadata-fail", context);
    attachTestAbi(module);
    StackClashOrphanOptions options;
    options.DynamicLocalArrayLoad = true;
    StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
        module, "stack_clash_metadata_fail", options);
    fixture.Function->setMetadata(
        "notdec.canary.check_removed",
        makeCanaryCheckRemovedSlotMetadata(context, "notdec_stack.native",
                                           20464));
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *failFunction = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
        module);
    llvm::BasicBlock *failBlock =
        llvm::BasicBlock::Create(context, "still.fail", fixture.Function);
    llvm::IRBuilder<> failBuilder(failBlock);
    failBuilder.CreateCall(voidType, failFunction, {});
    failBuilder.CreateUnreachable();

    auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
        "remaining __stack_chk_fail was ignored under check-removed metadata");
    ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                 "remaining __stack_chk_fail lost its FS_OFFSET load");
    ok &= expect(summary.OrphanStoresRemoved == 0,
                 "remaining __stack_chk_fail counted an orphan removal");
    ok &= verifyOk(
        module, "module failed verifier after metadata fail-call guard test");
  }
  return ok;
}

// 正例：单阶段内探测循环出口指针同时参与序言 canary store 与完整尾声
// __stack_chk_fail 检查；一次 runNativeStackCanaryCleanup 必须同步清除
// canary 检查、序言 store 与 FS_OFFSET load。
bool testStackClashLoopExitCanaryCheckAndStoreRemovedInOneRun() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-stack-clash-canary-check", context);
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *failFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "stack_clash_probe_check_canary", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "bb_loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "bb_exit", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 20528), nullptr, "notdec_stack.native");
  llvm::Value *initPtr = builder.CreateGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 20480, true),
      "notdec_stack.native.ptr");
  llvm::Value *initInt =
      builder.CreatePtrToInt(initPtr, i64Type, "notdec_stack.native.int");
  llvm::Value *boundInt =
      builder.CreatePtrToInt(frame, i64Type, "notdec_stack.native.bound");
  llvm::LoadInst *tlsBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "tls.base");
  llvm::Value *tlsAddress = builder.CreateAdd(
      tlsBase, llvm::ConstantInt::get(i64Type, 40), "tls.canary.addr");
  llvm::Value *tlsPointer =
      builder.CreateIntToPtr(tlsAddress, ptrType, "tls.canary.ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(i64Type, tlsPointer, "tls.canary");
  builder.CreateBr(loop);

  builder.SetInsertPoint(loop);
  llvm::PHINode *ptrPhi = builder.CreatePHI(ptrType, 2, "probe.ptr");
  llvm::PHINode *intPhi = builder.CreatePHI(i64Type, 2, "probe.int");
  llvm::Value *stepPtr = builder.CreateGEP(
      i8Type, ptrPhi, llvm::ConstantInt::get(i64Type, -4096, true),
      "probe.ptr.step");
  llvm::Value *nextInt = builder.CreateAdd(
      intPhi, llvm::ConstantInt::get(i64Type, -4096, true),
      "probe.int.step");
  llvm::Value *done = builder.CreateICmpEQ(nextInt, boundInt, "probe.done");
  builder.CreateCondBr(done, exit, loop);
  ptrPhi->addIncoming(initPtr, entry);
  ptrPhi->addIncoming(stepPtr, loop);
  intPhi->addIncoming(initInt, entry);
  intPhi->addIncoming(nextInt, loop);

  builder.SetInsertPoint(exit);
  llvm::Value *canarySlot = builder.CreateGEP(
      i8Type, ptrPhi, llvm::ConstantInt::get(i64Type, 16368, true),
      "canary.slot.ptr");
  llvm::StoreInst *canaryStore = builder.CreateStore(tlsCanary, canarySlot);
  llvm::WeakTrackingVH canaryStoreHandle(canaryStore);
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::Value *savedSlot = builder.CreateGEP(
      i8Type, ptrPhi, llvm::ConstantInt::get(i64Type, 16368, true),
      "saved.canary.ptr");
  llvm::LoadInst *savedCanary =
      builder.CreateLoad(i64Type, savedSlot, "saved.canary");
  llvm::LoadInst *checkBase =
      loadRegister(builder, fsOffset, "FS_OFFSET", "check.tls.base");
  llvm::Value *checkAddress = builder.CreateAdd(
      checkBase, llvm::ConstantInt::get(i64Type, 40), "check.tls.addr");
  llvm::Value *checkPointer =
      builder.CreateIntToPtr(checkAddress, ptrType, "check.tls.ptr");
  llvm::LoadInst *checkCanary =
      builder.CreateLoad(i64Type, checkPointer, "check.canary");
  llvm::Value *same =
      builder.CreateICmpEQ(savedCanary, checkCanary, "canary.same");
  builder.CreateCondBr(same, success, failBlock);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(voidType, failFunction, {});
  builder.CreateUnreachable();

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  bool ok = expect(summary.CanaryChecksRemoved == 1,
                   "stack-clash exit canary check was not removed");
  ok &= expect(
      canaryCheckRemovedMetadataHasSlot(
          function->getMetadata("notdec.canary.check_removed"),
          "notdec_stack.native", 20464),
      "stack-clash check removal did not record the exact canary slot");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(canaryStoreHandle) == nullptr,
      "single-run stack-clash cleanup kept the prologue canary store");
  ok &= expect(!hasCallTo(*function, "__stack_chk_fail"),
               "stack-clash exit canary kept the __stack_chk_fail call");
  ok &= expect(!hasRegisterLoad(*function, "FS_OFFSET"),
               "stack-clash exit canary kept an FS_OFFSET load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after stack-clash check removal");
}

struct StackClashConstFixture {
  llvm::Function *Function = nullptr;
  llvm::GlobalVariable *Rsp = nullptr;
};

StackClashConstFixture createStackClashConstAllocaFunction(
    llvm::Module &module, llvm::StringRef functionName,
    bool withEpilogueRestore, bool sharedProbeAddrAdd = false) {
  llvm::LLVMContext &context = module.getContext();
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zf = createRegisterGlobal(
      module, "ZF", llvm::Type::getInt8Ty(context), 0, 1);
  llvm::GlobalVariable *sf = nullptr;
  llvm::GlobalVariable *pf = nullptr;
  if (sharedProbeAddrAdd) {
    sf = createRegisterGlobal(module, "SF", llvm::Type::getInt8Ty(context),
                              0, 1);
    pf = createRegisterGlobal(module, "PF", llvm::Type::getInt8Ty(context),
                              0, 1);
  }
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "stack_clash_const_sink");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptr = llvm::PointerType::get(context, 0);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *alloc =
      llvm::BasicBlock::Create(context, "alloc", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *frameBase = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64, -8, true), "rbp.frame");
  storeRegister(builder, rbp, frameBase, "RBP");
  builder.CreateBr(alloc);
  builder.SetInsertPoint(alloc);
  llvm::LoadInst *rspBefore =
      loadRegister(builder, rsp, "RSP", "rsp.before");
  llvm::Value *newRsp = builder.CreateAdd(
      rspBefore, llvm::ConstantInt::get(i64, -32, true), "rsp.new");
  storeRegister(builder, rsp, newRsp, "RSP");
  llvm::Value *rspUnchanged =
      builder.CreateICmpEQ(newRsp, rspBefore, "rsp.unchanged");
  storeRegister(builder, zf,
                builder.CreateZExt(rspUnchanged,
                                   llvm::Type::getInt8Ty(context), "zf.rsp"),
                "ZF");
  llvm::LoadInst *rspAfter = loadRegister(builder, rsp, "RSP", "rsp.after");
  llvm::Value *probeAddress = builder.CreateAdd(
      rspAfter, llvm::ConstantInt::get(i64, 24, true), "probe.addr");
  if (!sharedProbeAddrAdd) {
    llvm::Value *probePtr =
        builder.CreateIntToPtr(probeAddress, ptr, "probe.ptr");
    llvm::Value *probeValue =
        builder.CreateLoad(i64, probePtr, "probe.value");
    llvm::Value *probeOr = builder.CreateOr(
        probeValue, llvm::ConstantInt::get(i64, 0), "probe.or");
    builder.CreateStore(probeOr, probePtr);
    llvm::Value *probeZero =
        builder.CreateICmpEQ(probeValue, llvm::ConstantInt::get(i64, 0),
                             "probe.zero");
    storeRegister(builder, zf,
                  builder.CreateZExt(probeZero,
                                     llvm::Type::getInt8Ty(context),
                                     "zf.probe"),
                  "ZF");
  } else {
    // Real O3/cp form: `orq $0, 24(%rsp)` expanded into three
    // inttoptr/load probes (SF/ZF/PF) sharing the single
    // `add %RSP, 24` AddrAdd.
    llvm::GlobalVariable *flagGlobals[3] = {sf, zf, pf};
    const char *flagNames[3] = {"SF", "ZF", "PF"};
    for (int index = 0; index < 3; ++index) {
      llvm::Value *probePtr =
          builder.CreateIntToPtr(probeAddress, ptr, "probe.ptr");
      llvm::Value *probeValue =
          builder.CreateLoad(i64, probePtr, "probe.value");
      llvm::Value *probeOr = builder.CreateOr(
          probeValue, llvm::ConstantInt::get(i64, 0), "probe.or");
      builder.CreateStore(probeOr, probePtr);
      llvm::Value *probeZero =
          builder.CreateICmpEQ(probeValue, llvm::ConstantInt::get(i64, 0),
                               "probe.zero");
      storeRegister(builder, flagGlobals[index],
                    builder.CreateZExt(probeZero,
                                       llvm::Type::getInt8Ty(context),
                                       "flag.probe"),
                    flagNames[index]);
    }
  }
  llvm::Value *plus = builder.CreateAdd(
      rspAfter, llvm::ConstantInt::get(i64, 15, true), "rsp.plus");
  storeRegister(builder, rax, plus, "RAX");
  llvm::Value *aligned = builder.CreateAnd(
      plus, llvm::ConstantInt::get(i64, -16, true), "rsp.aligned");
  storeRegister(builder, rax, aligned, "RAX");
  llvm::Value *bufferPtr =
      builder.CreateIntToPtr(aligned, ptr, "buffer.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64, 42), bufferPtr);
  builder.CreateStore(builder.CreateLoad(i64, bufferPtr, "buffer.load"),
                      sink);
  builder.CreateBr(exit);
  builder.SetInsertPoint(exit);
  if (withEpilogueRestore) {
    llvm::LoadInst *rbpLoad = loadRegister(builder, rbp, "RBP", "rbp.tail");
    storeRegister(builder, rsp, rbpLoad, "RSP");
  }
  builder.CreateRetVoid();
  return {function, rsp};
}

bool testStackClashConstantAllocaIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("stack-clash-const-alloca", context);
  attachTestAbi(module);
  StackClashConstFixture fixture =
      createStackClashConstAllocaFunction(module, "stack_clash_const", true);
  auto *function = fixture.Function;
  auto summary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  llvm::AllocaInst *dynAlloca = nullptr;
  bool candidateStoreKept = false;
  bool probeLoadKept = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.dyn_alloca")) {
      dynAlloca = alloca;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == fixture.Rsp) {
      auto *add = llvm::dyn_cast<llvm::BinaryOperator>(
          store->getValueOperand());
      auto *constant = add == nullptr
                           ? nullptr
                           : llvm::dyn_cast<llvm::ConstantInt>(
                                 add->getOperand(1));
      candidateStoreKept |=
          add != nullptr && add->getOpcode() == llvm::Instruction::Add &&
          constant != nullptr && constant->getSExtValue() == -32;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    auto *loadPtr =
        load == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::IntToPtrInst>(
                  load->getPointerOperand()->stripPointerCasts());
    auto *loadAdd = loadPtr == nullptr
                        ? nullptr
                        : llvm::dyn_cast<llvm::BinaryOperator>(
                              loadPtr->getOperand(0));
    auto *loadConst =
        loadAdd == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::ConstantInt>(loadAdd->getOperand(1));
    probeLoadKept |= load != nullptr && loadPtr != nullptr &&
                     loadAdd != nullptr &&
                     loadAdd->getOpcode() == llvm::Instruction::Add &&
                     loadConst != nullptr &&
                     loadConst->getSExtValue() == 24;
  }
  auto *arrayType =
      dynAlloca == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ArrayType>(dynAlloca->getAllocatedType());
  return expect(summary.FunctionsRewritten >= 1,
                "constant stack-clash function was not rewritten") &&
         expect(dynAlloca != nullptr,
                "constant stack-clash dyn alloca was not created") &&
         expect(arrayType != nullptr && arrayType->getNumElements() == 32 &&
                    arrayType->getElementType()->isIntegerTy(8),
                "constant stack-clash dyn alloca is not [32 x i8]") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAlign() == llvm::Align(16),
                "constant stack-clash dyn alloca does not have align 16") &&
         expect(!candidateStoreKept,
                "constant stack-clash rsp store was kept") &&
         expect(!probeLoadKept, "constant stack-clash probe load was kept") &&
         verifyOk(module,
                  "module failed verifier after constant stack-clash test");
}

bool testStackClashConstantSharedProbeAddrAddIsRewritten() {
  // Real O3/cp `bb_10028` form: three inttoptr/load probes (SF/ZF/PF)
  // share the single `add %RSP, 24` AddrAdd. Mode-1 validation must accept
  // AddrAdd users that are any candidate probe's Ptr, and cleanup must
  // delete the shared AddrAdd only after the last probe Ptr is gone.
  llvm::LLVMContext context;
  llvm::Module module("stack-clash-const-shared-probe-addr", context);
  attachTestAbi(module);
  StackClashConstFixture fixture = createStackClashConstAllocaFunction(
      module, "stack_clash_const_shared_probe", true,
      /*sharedProbeAddrAdd=*/true);
  auto *function = fixture.Function;
  auto summary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  llvm::AllocaInst *dynAlloca = nullptr;
  bool candidateStoreKept = false;
  bool probeLoadKept = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.dyn_alloca")) {
      dynAlloca = alloca;
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == fixture.Rsp) {
      auto *add = llvm::dyn_cast<llvm::BinaryOperator>(
          store->getValueOperand());
      auto *constant = add == nullptr
                           ? nullptr
                           : llvm::dyn_cast<llvm::ConstantInt>(
                                 add->getOperand(1));
      candidateStoreKept |=
          add != nullptr && add->getOpcode() == llvm::Instruction::Add &&
          constant != nullptr && constant->getSExtValue() == -32;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    auto *loadPtr =
        load == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::IntToPtrInst>(
                  load->getPointerOperand()->stripPointerCasts());
    auto *loadAdd = loadPtr == nullptr
                        ? nullptr
                        : llvm::dyn_cast<llvm::BinaryOperator>(
                              loadPtr->getOperand(0));
    auto *loadConst =
        loadAdd == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::ConstantInt>(loadAdd->getOperand(1));
    probeLoadKept |= load != nullptr && loadPtr != nullptr &&
                     loadAdd != nullptr &&
                     loadAdd->getOpcode() == llvm::Instruction::Add &&
                     loadConst != nullptr &&
                     loadConst->getSExtValue() == 24;
  }
  auto *arrayType =
      dynAlloca == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ArrayType>(dynAlloca->getAllocatedType());
  return expect(summary.FunctionsRewritten >= 1,
                "shared-AddrAdd stack-clash function was not rewritten") &&
         expect(dynAlloca != nullptr,
                 "shared-AddrAdd dyn alloca was not created") &&
         expect(arrayType != nullptr && arrayType->getNumElements() == 32 &&
                    arrayType->getElementType()->isIntegerTy(8),
                "shared-AddrAdd dyn alloca is not [32 x i8]") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAlign() == llvm::Align(16),
                "shared-AddrAdd dyn alloca does not have align 16") &&
         expect(!candidateStoreKept,
                "shared-AddrAdd rsp store was kept") &&
         expect(!probeLoadKept, "shared-AddrAdd probe load was kept") &&
         verifyOk(module,
                  "module failed verifier after shared-AddrAdd test");
}

struct StackClashProbeLoopParts {
   llvm::Function *Function = nullptr;
   llvm::Value *Rounded = nullptr;
   llvm::BasicBlock *Header = nullptr;
  llvm::BasicBlock *Loop = nullptr;
  llvm::BasicBlock *Tail = nullptr;
  llvm::BasicBlock *TailProbe = nullptr;
  llvm::BasicBlock *Done = nullptr;
  llvm::GlobalVariable *RemReg = nullptr;
};

StackClashProbeLoopParts createStackClashProbeLoopFunction(
    llvm::Module &module, llvm::StringRef functionName,
    bool externalCallInLoop, bool distinctHeaderRspLoads = false,
    bool narrowTailRemCmp = false,
    bool foldedFramePointerEpilogue = false,
    bool tailPartialWriteRem = false) {
  llvm::LLVMContext &context = module.getContext();
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *zf = createRegisterGlobal(
      module, "ZF", llvm::Type::getInt8Ty(context), 0, 1);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i16 = llvm::Type::getInt16Ty(context);
  auto *ptr = llvm::PointerType::get(context, 0);
  // Real-O3 partial_write form: remainder lives in @RDX
  // (`and $0xfff, %edx`), so the loop target lives in @RAX instead.
  // Otherwise the remainder lives in @RAX and the target in @RDX.
  llvm::GlobalVariable *targetRegGlobal = tailPartialWriteRem ? rax : rdx;
  llvm::GlobalVariable *remRegGlobal = tailPartialWriteRem ? rdx : rax;
  llvm::Function *partialWrite = nullptr;
  if (tailPartialWriteRem) {
    partialWrite =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
            module, ptr, llvm::Type::getInt32Ty(context), 64, 32);
  }
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(module, ptr, i16,
                                                              64, 16);
  llvm::Function *externalSideEffect = nullptr;
  if (externalCallInLoop) {
    auto *externalType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    externalSideEffect = llvm::Function::Create(
        externalType, llvm::GlobalValue::ExternalLinkage,
        "stack_clash_external_side_effect", module);
  }
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *tail =
      llvm::BasicBlock::Create(context, "tail", function);
  llvm::BasicBlock *tailProbe =
      llvm::BasicBlock::Create(context, "tail_probe", function);
  llvm::BasicBlock *done =
      llvm::BasicBlock::Create(context, "done", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry = loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *frameBase = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64, -8, true), "rbp.frame");
  storeRegister(builder, rbp, frameBase, "RBP");
  builder.CreateBr(header);
  builder.SetInsertPoint(header);
  llvm::LoadInst *raw = loadRegister(builder, rax, "RAX", "raw.size");
  llvm::Value *pages = builder.CreateAnd(
      raw, llvm::ConstantInt::get(i64, -4096, true), "pages");
  llvm::LoadInst *rsp0 = loadRegister(builder, rsp, "RSP", "rsp0");
  llvm::Value *target =
      builder.CreateSub(rsp0, pages, "target");
  storeRegister(builder, targetRegGlobal, target,
                tailPartialWriteRem ? "RAX" : "RDX");
  llvm::Value *rounded = builder.CreateAnd(
      raw, llvm::ConstantInt::get(i64, -16, true), "rounded");
  storeRegister(builder, remRegGlobal, rounded,
                tailPartialWriteRem ? "RDX" : "RAX");
  llvm::LoadInst *rspForCmp = rsp0;
  if (distinctHeaderRspLoads) {
    // Real O3 IR: header compare uses a second, independent load @RSP
    // (%rsp1), distinct from the load used by `sub %rsp0, %pages`, with no
    // store @RSP in between.
    rspForCmp = loadRegister(builder, rsp, "RSP", "rsp0.for.cmp");
  }
  llvm::Value *atTarget =
      builder.CreateICmpEQ(rspForCmp, target, "rsp0.eq.target");
  builder.CreateCondBr(atTarget, tail, loop);
  builder.SetInsertPoint(loop);
  llvm::LoadInst *rspLoop = loadRegister(builder, rsp, "RSP", "rsp.loop");
  llvm::Value *loopNewRsp = builder.CreateAdd(
      rspLoop, llvm::ConstantInt::get(i64, -4096, true), "rsp.loop.new");
  storeRegister(builder, rsp, loopNewRsp, "RSP");
  llvm::Value *loopUnchanged =
      builder.CreateICmpEQ(loopNewRsp, rspLoop, "rsp.loop.unchanged");
  storeRegister(builder, zf,
                builder.CreateZExt(loopUnchanged,
                                   llvm::Type::getInt8Ty(context), "zf.loop"),
                "ZF");
  if (externalSideEffect != nullptr) {
    builder.CreateCall(externalSideEffect->getFunctionType(),
                       externalSideEffect, {});
  }
  llvm::LoadInst *rspProbe =
      loadRegister(builder, rsp, "RSP", "rsp.loop.probe");
  llvm::Value *probeAddress = builder.CreateAdd(
      rspProbe, llvm::ConstantInt::get(i64, 4088, true), "loop.probe.addr");
  llvm::Value *probePtr =
      builder.CreateIntToPtr(probeAddress, ptr, "loop.probe.ptr");
  llvm::Value *probeValue =
      builder.CreateLoad(i64, probePtr, "loop.probe.value");
  llvm::Value *probeOr = builder.CreateOr(
      probeValue, llvm::ConstantInt::get(i64, 0), "loop.probe.or");
  builder.CreateStore(probeOr, probePtr);
  llvm::LoadInst *rspCmp = loadRegister(builder, rsp, "RSP", "rsp.cmp");
  llvm::LoadInst *targetCmp =
      loadRegister(builder, targetRegGlobal,
                   tailPartialWriteRem ? "RAX" : "RDX", "target.cmp");
  llvm::Value *reachedTarget =
      builder.CreateICmpEQ(rspCmp, targetCmp, "rsp.eq.target");
  builder.CreateCondBr(reachedTarget, tail, loop);
  builder.SetInsertPoint(tail);
  if (tailPartialWriteRem) {
    // `and $0xfff, %edx` lifted to
    // `call void @notdec.partial_write.i64.i32(@RDX, ...)` in TailBB;
    // @RDX is the remainder register (allowedReg for the TailBB check).
    auto *i32 = llvm::Type::getInt32Ty(context);
    llvm::LoadInst *rdxBefore =
        loadRegister(builder, rdx, "RDX", "rem.rdx.before");
    llvm::Value *rdxMasked = builder.CreateAnd(
        builder.CreateTrunc(rdxBefore, i32, "rem.rdx.low32"),
        llvm::ConstantInt::get(i32, 4095), "rem.rdx.masked");
    builder.CreateCall(
        partialWrite,
        {rdx, rdxMasked, llvm::ConstantInt::get(i64, 0)});
  }
  llvm::Value *remRaw = builder.CreateCall(
      partialRead,
      {remRegGlobal, llvm::ConstantInt::get(i64, 0)}, "rem.raw");
  llvm::Value *rem16 = builder.CreateAnd(
      remRaw, llvm::ConstantInt::get(i16, 4095), "rem.low16");
  llvm::Value *rem = builder.CreateZExt(rem16, i64, "rem");
  llvm::LoadInst *rspTail = loadRegister(builder, rsp, "RSP", "rsp.tail");
  llvm::Value *tailNewRsp =
      builder.CreateSub(rspTail, rem, "rsp.tail.new");
  storeRegister(builder, rsp, tailNewRsp, "RSP");
  llvm::Value *remZero = nullptr;
  if (narrowTailRemCmp) {
    // InstCombine-narrowed form: icmp eq i16 %rem16, 0.
    remZero = builder.CreateICmpEQ(
        rem16, llvm::ConstantInt::get(i16, 0), "rem.zero.narrow");
  } else {
    remZero = builder.CreateICmpEQ(rem, llvm::ConstantInt::get(i64, 0),
                                   "rem.zero");
  }
  builder.CreateCondBr(remZero, done, tailProbe);
  builder.SetInsertPoint(tailProbe);
  llvm::LoadInst *rspTailProbe =
      loadRegister(builder, rsp, "RSP", "rsp.tail.probe");
  llvm::Value *tailProbeAddress = builder.CreateAdd(
      rspTailProbe, llvm::ConstantInt::get(i64, 4088, true),
      "tail.probe.addr");
  llvm::Value *tailProbePtr =
      builder.CreateIntToPtr(tailProbeAddress, ptr, "tail.probe.ptr");
  llvm::Value *tailProbeValue =
      builder.CreateLoad(i64, tailProbePtr, "tail.probe.value");
  llvm::Value *tailProbeOr = builder.CreateOr(
      tailProbeValue, llvm::ConstantInt::get(i64, 0), "tail.probe.or");
  builder.CreateStore(tailProbeOr, tailProbePtr);
  builder.CreateBr(done);
  builder.SetInsertPoint(done);
  llvm::LoadInst *rspDone = loadRegister(builder, rsp, "RSP", "rsp.done");
  llvm::Value *plus = builder.CreateAdd(
      rspDone, llvm::ConstantInt::get(i64, 15, true), "done.plus");
  storeRegister(builder, rax, plus, "RAX");
  llvm::Value *buffer = builder.CreateAnd(
      plus, llvm::ConstantInt::get(i64, -16, true), "done.buffer");
  storeRegister(builder, rax, buffer, "RAX");
  llvm::Value *bufferPtr =
      builder.CreateIntToPtr(buffer, ptr, "done.buffer.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64, 7), bufferPtr);
  builder.CreateBr(exit);
  builder.SetInsertPoint(exit);
  if (foldedFramePointerEpilogue) {
    // Post-phase-0 form of `add (load @RBP), -40`: replaceFramePointerLoads
    // folds the load to the entry setter value (frameBase), leaving
    // `store @RSP, add(setterValue, -40)` in the epilogue.
    llvm::Value *epilogueRsp = builder.CreateAdd(
        frameBase, llvm::ConstantInt::get(i64, -40, true),
        "rsp.epilogue.folded");
    storeRegister(builder, rsp, epilogueRsp, "RSP");
  } else {
    llvm::LoadInst *rbpLoad = loadRegister(builder, rbp, "RBP", "rbp.tail");
    storeRegister(builder, rsp, rbpLoad, "RSP");
  }
  builder.CreateRetVoid();
  return {function, rounded, header, loop, tail, tailProbe, done,
          remRegGlobal};
}

bool testStackClashProbeLoopAllocaIsRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("stack-clash-probe-loop-alloca", context);
  attachTestAbi(module);
  StackClashProbeLoopParts parts =
      createStackClashProbeLoopFunction(module, "stack_clash_probe_loop",
                                        false);
  auto *function = parts.Function;
  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  llvm::AllocaInst *dynAlloca = nullptr;
  bool deadBlockKept = false;
  bool remStoreKept = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.dyn_alloca")) {
      dynAlloca = alloca;
    }
  }
  for (llvm::BasicBlock &block : *function) {
    deadBlockKept |= block.getName() == "loop" || block.getName() == "tail" ||
                     block.getName() == "tail_probe";
    if (&block != parts.Header) {
      continue;
    }
    for (llvm::Instruction &instruction : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      auto *andOp = store == nullptr
                        ? nullptr
                        : llvm::dyn_cast<llvm::BinaryOperator>(
                              store->getValueOperand());
      if (store == nullptr ||
          store->getPointerOperand()->stripPointerCasts() != parts.RemReg ||
          andOp == nullptr ||
          andOp->getOpcode() != llvm::Instruction::And) {
        continue;
      }
      for (int index = 0; index < 2; ++index) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(andOp->getOperand(index));
        remStoreKept |= andOp->getOperand(1 - index) == parts.Rounded &&
                        constant != nullptr &&
                        constant->getSExtValue() == 4095;
      }
    }
  }
  auto *headerBranch =
      llvm::dyn_cast<llvm::BranchInst>(parts.Header->getTerminator());
  bool headerBranchesToDone =
      headerBranch != nullptr && headerBranch->isUnconditional() &&
      headerBranch->getSuccessor(0) == parts.Done;
  return expect(dynAlloca != nullptr,
                "probe-loop dyn alloca was not created") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAllocatedType()->isIntegerTy(8) &&
                    dynAlloca->getArraySize() == parts.Rounded,
                "probe-loop dyn alloca does not use rounded size") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAlign() == llvm::Align(16),
                "probe-loop dyn alloca does not have align 16") &&
         expect(!deadBlockKept, "probe-loop dead blocks were kept") &&
         expect(headerBranchesToDone,
                "probe-loop header does not branch directly to done") &&
         expect(remStoreKept,
                "probe-loop rounded remainder store was not inserted") &&
         verifyOk(module,
                  "module failed verifier after probe-loop stack-clash test");
}

bool testStackClashProbeLoopRealO3FormsAreRewritten() {
  // Real O3/cp FUN_ed10 shapes, all three at once: (1) header compare uses
  // a second independent load @RSP distinct from the `sub` load, with no
  // store @RSP between them; (2) tail compare is InstCombine-narrowed to
  // `icmp eq i16 %rem16, 0`; (3) epilogue is the phase-0-folded
  // `store @RSP, add(setterValue, -40)`. If any matcher fix regresses, the
  // probe-loop rewrite bails out and this test fails.
  llvm::LLVMContext context;
  llvm::Module module("stack-clash-probe-loop-real-o3", context);
  attachTestAbi(module);
  StackClashProbeLoopParts parts = createStackClashProbeLoopFunction(
      module, "stack_clash_probe_loop_real_o3", false,
      /*distinctHeaderRspLoads=*/true, /*narrowTailRemCmp=*/true,
      /*foldedFramePointerEpilogue=*/true);
  auto *function = parts.Function;
  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  llvm::AllocaInst *dynAlloca = nullptr;
  bool deadBlockKept = false;
  bool remStoreKept = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.dyn_alloca")) {
      dynAlloca = alloca;
    }
  }
  for (llvm::BasicBlock &block : *function) {
    deadBlockKept |= block.getName() == "loop" || block.getName() == "tail" ||
                     block.getName() == "tail_probe";
    if (&block != parts.Header) {
      continue;
    }
    for (llvm::Instruction &instruction : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      auto *andOp = store == nullptr
                        ? nullptr
                        : llvm::dyn_cast<llvm::BinaryOperator>(
                              store->getValueOperand());
      if (store == nullptr ||
          store->getPointerOperand()->stripPointerCasts() != parts.RemReg ||
          andOp == nullptr ||
          andOp->getOpcode() != llvm::Instruction::And) {
        continue;
      }
      for (int index = 0; index < 2; ++index) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(andOp->getOperand(index));
        remStoreKept |= andOp->getOperand(1 - index) == parts.Rounded &&
                        constant != nullptr &&
                        constant->getSExtValue() == 4095;
      }
    }
  }
  auto *headerBranch =
      llvm::dyn_cast<llvm::BranchInst>(parts.Header->getTerminator());
  bool headerBranchesToDone =
      headerBranch != nullptr && headerBranch->isUnconditional() &&
      headerBranch->getSuccessor(0) == parts.Done;
  return expect(dynAlloca != nullptr,
                "real-O3 probe-loop dyn alloca was not created") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAllocatedType()->isIntegerTy(8) &&
                    dynAlloca->getArraySize() == parts.Rounded,
                "real-O3 probe-loop dyn alloca does not use rounded size") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAlign() == llvm::Align(16),
                "real-O3 probe-loop dyn alloca does not have align 16") &&
         expect(!deadBlockKept, "real-O3 probe-loop dead blocks were kept") &&
         expect(headerBranchesToDone,
                "real-O3 probe-loop header does not branch directly to done") &&
         expect(remStoreKept,
                "real-O3 probe-loop rounded remainder store was not inserted") &&
         verifyOk(module,
                  "module failed verifier after real-O3 probe-loop test");
}

bool testStackClashProbeLoopTailPartialWriteIsRewritten() {
  // Real O3/cp `bb_11677` form: TailBB contains
  // `call void @notdec.partial_write.i64.i32(@RDX, ...)` (from
  // `and $0xfff, %edx`), where @RDX is the remainder register. The
  // TailBB side-effect check must allow a partial_write to the allowed
  // remainder register instead of rejecting it as an impure call.
  llvm::LLVMContext context;
  llvm::Module module("stack-clash-probe-loop-tail-partial-write", context);
  attachTestAbi(module);
  StackClashProbeLoopParts parts = createStackClashProbeLoopFunction(
      module, "stack_clash_probe_loop_tail_partial_write", false,
      /*distinctHeaderRspLoads=*/false, /*narrowTailRemCmp=*/false,
      /*foldedFramePointerEpilogue=*/false,
      /*tailPartialWriteRem=*/true);
  auto *function = parts.Function;
  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  llvm::AllocaInst *dynAlloca = nullptr;
  bool deadBlockKept = false;
  bool remStoreKept = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.dyn_alloca")) {
      dynAlloca = alloca;
    }
  }
  for (llvm::BasicBlock &block : *function) {
    deadBlockKept |= block.getName() == "loop" || block.getName() == "tail" ||
                     block.getName() == "tail_probe";
    if (&block != parts.Header) {
      continue;
    }
    for (llvm::Instruction &instruction : block) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
      auto *andOp = store == nullptr
                        ? nullptr
                        : llvm::dyn_cast<llvm::BinaryOperator>(
                              store->getValueOperand());
      if (store == nullptr ||
          store->getPointerOperand()->stripPointerCasts() != parts.RemReg ||
          andOp == nullptr ||
          andOp->getOpcode() != llvm::Instruction::And) {
        continue;
      }
      for (int index = 0; index < 2; ++index) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(andOp->getOperand(index));
        remStoreKept |= andOp->getOperand(1 - index) == parts.Rounded &&
                        constant != nullptr &&
                        constant->getSExtValue() == 4095;
      }
    }
  }
  auto *headerBranch =
      llvm::dyn_cast<llvm::BranchInst>(parts.Header->getTerminator());
  bool headerBranchesToDone =
      headerBranch != nullptr && headerBranch->isUnconditional() &&
      headerBranch->getSuccessor(0) == parts.Done;
  return expect(dynAlloca != nullptr,
                "tail-partial-write probe-loop dyn alloca was not created") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAllocatedType()->isIntegerTy(8) &&
                    dynAlloca->getArraySize() == parts.Rounded,
                "tail-partial-write dyn alloca does not use rounded size") &&
         expect(dynAlloca != nullptr &&
                    dynAlloca->getAlign() == llvm::Align(16),
                "tail-partial-write dyn alloca does not have align 16") &&
         expect(!deadBlockKept,
                "tail-partial-write probe-loop dead blocks were kept") &&
         expect(headerBranchesToDone,
                "tail-partial-write header does not branch directly to done") &&
         expect(remStoreKept,
                "tail-partial-write rounded remainder store was not inserted") &&
         verifyOk(module,
                  "module failed verifier after tail-partial-write test");
}

bool testStackClashDynamicAllocaGuardsSkip() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-clash-const-no-epilogue", context);
    attachTestAbi(module);
    StackClashConstFixture fixture = createStackClashConstAllocaFunction(
        module, "stack_clash_const_no_epilogue", false);
    notdec::bin2llvm::runNativeStackFrameRewrite(module);
    ok &= expect(!hasNamedAlloca(*fixture.Function,
                                 "notdec_stack.dyn_alloca"),
                 "constant stack-clash without epilogue was rewritten") &&
          verifyOk(module,
                   "module failed verifier after no-epilogue guard test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-clash-loop-external-call", context);
    attachTestAbi(module);
    StackClashProbeLoopParts parts = createStackClashProbeLoopFunction(
        module, "stack_clash_loop_external", true);
    notdec::bin2llvm::runNativeStackFrameRewrite(module);
    bool loopKept = false;
    for (llvm::BasicBlock &block : *parts.Function) {
      loopKept |= block.getName() == "loop";
    }
    ok &= expect(!hasNamedAlloca(*parts.Function,
                                 "notdec_stack.dyn_alloca"),
                 "probe loop with external call was rewritten") &&
          expect(loopKept, "probe loop with external call was removed") &&
          verifyOk(module,
                   "module failed verifier after external-call guard test");
  }
  return ok;
}

bool testNonEscapingNativeFrameSlotsAreSplitAndPromoted() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-promote", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *fnType = llvm::FunctionType::get(i64Type, {i1Type}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "split_frame_slots", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *join =
      llvm::BasicBlock::Create(context, "join", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
  llvm::Value *slot16 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "slot16.ptr");
  builder.CreateCondBr(function->getArg(0), left, right);

  builder.SetInsertPoint(left);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 11), slot0);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 22), slot16);
  builder.CreateBr(join);

  builder.SetInsertPoint(right);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 33), slot0);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 44), slot16);
  builder.CreateBr(join);

  builder.SetInsertPoint(join);
  llvm::LoadInst *slot0Value =
      builder.CreateLoad(i64Type, slot0, "slot0.value");
  llvm::LoadInst *slot16Value =
      builder.CreateLoad(i32Type, slot16, "slot16.value");
  llvm::Value *slot16Wide =
      builder.CreateZExt(slot16Value, i64Type, "slot16.wide");
  builder.CreateRet(
      builder.CreateAdd(slot0Value, slot16Wide, "frame.sum"));

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  unsigned i64Phis = 0;
  unsigned i32Phis = 0;
  bool hasMemoryAccess = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      i64Phis += phi->getType()->isIntegerTy(64) ? 1 : 0;
      i32Phis += phi->getType()->isIntegerTy(32) ? 1 : 0;
    }
    hasMemoryAccess |=
        llvm::isa<llvm::LoadInst>(inst) || llvm::isa<llvm::StoreInst>(inst);
  }
  return expect(summary.SplitNonEscapingSlots == 2,
                "non-escaping frame slots were not split") &&
         expect(summary.PromotedSplitSlots == 2,
                "split frame slots were not promoted") &&
         expect(i64Phis == 1 && i32Phis == 1,
                "promoted frame slots did not become typed PHIs") &&
         expect(!hasMemoryAccess,
                "promoted frame slots left load/store instructions") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "split slot allocas remained after promotion") &&
         verifyOk(module,
                  "module failed verifier after stack slot split promotion");
}

bool testNonEscapingNativeFrameOverlappingSlotKeptInFrame() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-overlap", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "split_overlap_sink64");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "split_overlap_sink32");
  auto *fnType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "split_overlap_frame",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  llvm::Value *slotA = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "slot_a.ptr");
  llvm::Value *slotB = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "slot_b.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), slotA);
  llvm::LoadInst *slotAValue =
      builder.CreateLoad(i64Type, slotA, "slot_a.value");
  builder.CreateStore(slotAValue, sink64);
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), slotB);
  llvm::LoadInst *slotBValue =
      builder.CreateLoad(i32Type, slotB, "slot_b.narrow");
  builder.CreateStore(slotBValue, sink32);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool slotBStoreKept = false;
  bool slotBLoadKept = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      slotBStoreKept |= store->getPointerOperand() == slotB;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      slotBLoadKept |= load->getPointerOperand() == slotB;
    }
  }
  return expect(summary.SplitNonEscapingSlots == 1,
                "overlapping slot group was split with clean slot") &&
         expect(summary.PromotedSplitSlots == 1,
                "clean overlapping-frame slot was not promoted") &&
         expect(slotBStoreKept && slotBLoadKept,
                "overlapping slot was not kept in the original frame") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "split slot alloca remained after promotion") &&
         verifyOk(module,
                  "module failed verifier after overlapping slot split test");
}

bool testEscapingNativeFrameIsNeverSplit() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-slot-split-escape-ptrtoint", context);
    module.setDataLayout("e-p:64:64");
    attachTestAbi(module);
    auto *byteType = llvm::Type::getInt8Ty(context);
    auto *i64TypeLocal = llvm::Type::getInt64Ty(context);
    auto *sink64 = new llvm::GlobalVariable(
        module, i64TypeLocal, false, llvm::GlobalValue::ExternalLinkage,
        nullptr, "escape_sink64");
    auto *sinkInt = new llvm::GlobalVariable(
        module, i64TypeLocal, false, llvm::GlobalValue::ExternalLinkage,
        nullptr, "escape_sink_int");
    auto *fnType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *function = llvm::Function::Create(
        fnType, llvm::GlobalValue::ExternalLinkage, "frame_ptrtoint_escape",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(byteType, 32), nullptr, "notdec_stack.native");
    llvm::Value *slot0 = builder.CreateInBoundsGEP(
        byteType, frame, llvm::ConstantInt::get(i64TypeLocal, 0), "slot0.ptr");
    builder.CreateStore(llvm::ConstantInt::get(i64TypeLocal, 5), slot0);
    llvm::LoadInst *slot0Value =
        builder.CreateLoad(i64TypeLocal, slot0, "slot0.value");
    builder.CreateStore(slot0Value, sink64);
    llvm::Value *escapePtr = builder.CreateInBoundsGEP(
        byteType, frame, llvm::ConstantInt::get(i64TypeLocal, 24),
        "escape.ptr");
    llvm::Value *escapeInt =
        builder.CreatePtrToInt(escapePtr, i64TypeLocal, "escape.int");
    builder.CreateStore(escapeInt, sinkInt);
    builder.CreateRetVoid();

    notdec::bin2llvm::NativeStackFrameCleanupOptions options;
    options.StackPointerRegister = "RSP";
    options.Registers = {"RSP"};
    auto summary =
        notdec::bin2llvm::runNativeStackFrameCleanup(module, options);
    bool slotLoadKept = false;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        slotLoadKept |= load->getPointerOperand() == slot0;
      }
    }
    ok &= expect(summary.SplitNonEscapingSlots == 0,
                 "ptrtoint-escaping frame was split") &&
          expect(summary.PromotedSplitSlots == 0,
                 "ptrtoint-escaping frame slot was promoted") &&
          expect(slotLoadKept,
                 "ptrtoint-escaping frame slot access was removed") &&
          expect(!hasNamedAlloca(*function, "stack_slot_"),
                 "ptrtoint-escaping frame created a slot alloca") &&
          verifyOk(module, "module failed verifier after ptrtoint escape test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-slot-split-escape-call", context);
    module.setDataLayout("e-p:64:64");
    attachTestAbi(module);
    auto *byteType = llvm::Type::getInt8Ty(context);
    auto *i64TypeLocal = llvm::Type::getInt64Ty(context);
    auto *ptrType = llvm::PointerType::get(context, 0);
    auto *sink64 = new llvm::GlobalVariable(
        module, i64TypeLocal, false, llvm::GlobalValue::ExternalLinkage,
        nullptr, "escape_call_sink64");
    auto *calleeType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                                false);
    llvm::Function *callee = llvm::Function::Create(
        calleeType, llvm::GlobalValue::ExternalLinkage, "consume_frame_pointer",
        module);
    auto *fnType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::Function *function = llvm::Function::Create(
        fnType, llvm::GlobalValue::ExternalLinkage, "frame_call_escape",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(byteType, 32), nullptr, "notdec_stack.native");
    llvm::Value *slot0 = builder.CreateInBoundsGEP(
        byteType, frame, llvm::ConstantInt::get(i64TypeLocal, 0), "slot0.ptr");
    builder.CreateStore(llvm::ConstantInt::get(i64TypeLocal, 9), slot0);
    llvm::LoadInst *slot0Value =
        builder.CreateLoad(i64TypeLocal, slot0, "slot0.value");
    builder.CreateStore(slot0Value, sink64);
    builder.CreateCall(callee, {frame});
    builder.CreateRetVoid();

    notdec::bin2llvm::NativeStackFrameCleanupOptions options;
    options.StackPointerRegister = "RSP";
    options.Registers = {"RSP"};
    auto summary =
        notdec::bin2llvm::runNativeStackFrameCleanup(module, options);
    bool slotLoadKept = false;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        slotLoadKept |= load->getPointerOperand() == slot0;
      }
    }
    ok &= expect(summary.SplitNonEscapingSlots == 0,
                 "call-escaping frame was split") &&
          expect(summary.PromotedSplitSlots == 0,
                 "call-escaping frame slot was promoted") &&
          expect(slotLoadKept,
                 "call-escaping frame slot access was removed") &&
          expect(!hasNamedAlloca(*function, "stack_slot_"),
                 "call-escaping frame created a slot alloca") &&
          verifyOk(module, "module failed verifier after call escape test");
  }
  return ok;
}

bool testDynamicGepNativeFrameIsNeverSplit() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-dynamic-gep", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *byteType = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dynamic_gep_sink64");
  auto *sink8 = new llvm::GlobalVariable(
      module, byteType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dynamic_gep_sink8");
  auto *fnType = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                         {i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "frame_dynamic_gep", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(byteType, 32), nullptr, "notdec_stack.native");
  llvm::Value *dynamicPtr = builder.CreateInBoundsGEP(
      byteType, frame, function->getArg(0), "dynamic.ptr");
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      byteType, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 9), slot0);
  llvm::LoadInst *slot0Value =
      builder.CreateLoad(i64Type, slot0, "slot0.value");
  builder.CreateStore(slot0Value, sink64);
  llvm::LoadInst *dynamicValue =
      builder.CreateLoad(byteType, dynamicPtr, "dynamic.value");
  builder.CreateStore(dynamicValue, sink8);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);
  bool slotLoadKept = false;
  bool dynamicLoadKept = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      slotLoadKept |= load->getPointerOperand() == slot0;
      dynamicLoadKept |= load->getPointerOperand() == dynamicPtr;
    }
  }
  return expect(summary.SplitNonEscapingSlots == 0,
                "dynamic-GEP frame was split") &&
         expect(summary.PromotedSplitSlots == 0,
                "dynamic-GEP frame slot was promoted") &&
         expect(slotLoadKept && dynamicLoadKept,
                "dynamic-GEP frame accesses were removed") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "dynamic-GEP frame created a slot alloca") &&
         verifyOk(module, "module failed verifier after dynamic GEP test");
}

bool testPtrToIntRoundTripNativeFrameSlotsAreSplitAndPromoted() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-ptrtoint-roundtrip", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *fnType = llvm::FunctionType::get(i64Type, {}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "split_ptrtoint_roundtrip",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64Type);
  llvm::Value *slotInt = builder.CreateAdd(
      frameInt, llvm::ConstantInt::get(i64Type, 16));
  llvm::Value *slot = builder.CreateIntToPtr(slotInt, ptrType);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 42), slot);
  llvm::LoadInst *loaded = builder.CreateLoad(i64Type, slot, "slot.value");
  builder.CreateRet(loaded);

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary = notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool hasMemoryAccess = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    hasMemoryAccess |=
        llvm::isa<llvm::LoadInst>(inst) || llvm::isa<llvm::StoreInst>(inst);
  }
  return expect(summary.SplitNonEscapingSlots == 1,
                "ptrtoint round-trip frame slot was not split") &&
         expect(summary.PromotedSplitSlots == 1,
                "ptrtoint round-trip frame slot was not promoted") &&
         expect(!hasMemoryAccess,
                "ptrtoint round-trip slot left load/store instructions") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "ptrtoint round-trip split slot alloca remained") &&
         verifyOk(module,
                  "module failed verifier after ptrtoint round-trip split");
}

bool testAlignedNonEscapingFrameSlotsAreSplitAndPromoted() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-aligned", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *fnType = llvm::FunctionType::get(i64Type, {}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "split_aligned_frame_slots",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.aligned");
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 11), slot0);
  llvm::LoadInst *slot0Value =
      builder.CreateLoad(i64Type, slot0, "slot0.value");

  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64Type);
  llvm::Value *slot16Int = builder.CreateAdd(
      frameInt, llvm::ConstantInt::get(i64Type, 16));
  llvm::Value *slot16 = builder.CreateIntToPtr(slot16Int, ptrType);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 22), slot16);
  llvm::LoadInst *slot16Value =
      builder.CreateLoad(i32Type, slot16, "slot16.value");
  llvm::Value *slot16Wide =
      builder.CreateZExt(slot16Value, i64Type, "slot16.wide");
  builder.CreateRet(
      builder.CreateAdd(slot0Value, slot16Wide, "frame.sum"));

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary = notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool hasMemoryAccess = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    hasMemoryAccess |=
        llvm::isa<llvm::LoadInst>(inst) || llvm::isa<llvm::StoreInst>(inst);
  }
  return expect(summary.SplitNonEscapingSlots == 2,
                "aligned non-escaping frame slots were not split") &&
         expect(summary.PromotedSplitSlots == 2,
                "aligned non-escaping frame slots were not promoted") &&
         expect(!hasMemoryAccess,
                "aligned split slots left load/store instructions") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "aligned split slot alloca remained") &&
         verifyOk(module,
                  "module failed verifier after aligned frame slot split");
}

bool testEscapingNativeFrameWithExternalCallIsNeverSplit() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-escape-external-call", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "escape_call_split_sink64");
  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "consume_frame_slice",
      module);
  auto *fnType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "frame_call_slice_escape",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 5), slot0);
  llvm::LoadInst *slot0Value =
      builder.CreateLoad(i64Type, slot0, "slot0.value");
  builder.CreateStore(slot0Value, sink64);
  llvm::Value *escapePtr = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 24), "escape.ptr");
  builder.CreateCall(callee, {escapePtr});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary = notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool slot0LoadKept = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      slot0LoadKept |= load->getPointerOperand() == slot0;
    }
  }
  return expect(summary.SplitNonEscapingSlots == 0,
                "call-escaping frame split a seemingly clean low slot") &&
         expect(summary.PromotedSplitSlots == 0,
                "call-escaping frame promoted a seemingly clean low slot") &&
         expect(slot0LoadKept,
                "call-escaping frame low slot access was removed") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "call-escaping frame created a slot alloca") &&
         verifyOk(module,
                  "module failed verifier after call-slice escape test");
}

bool testOverlappingMixedWidthFrameSlotGroupKeptWhileCleanSlotSplit() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-mixed-overlap", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_overlap_sink64");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_overlap_sink32");
  auto *fnType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "frame_mixed_overlap",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
  llvm::Value *slot8 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "slot8.ptr");
  llvm::Value *slot12 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 12), "slot12.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), slot0);
  llvm::LoadInst *slot0Value =
      builder.CreateLoad(i64Type, slot0, "slot0.value");
  builder.CreateStore(slot0Value, sink64);
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), slot8);
  llvm::LoadInst *slot12Value =
      builder.CreateLoad(i32Type, slot12, "slot12.narrow");
  builder.CreateStore(slot12Value, sink32);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary = notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool slot8StoreKept = false;
  bool slot12LoadKept = false;
  unsigned remainingLoads = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      slot8StoreKept |= store->getPointerOperand() == slot8;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      ++remainingLoads;
      slot12LoadKept |= load->getPointerOperand() == slot12;
    }
  }
  return expect(summary.SplitNonEscapingSlots == 1,
                "clean slot not split while overlapping group kept") &&
         expect(summary.PromotedSplitSlots == 1,
                "clean slot not promoted while overlapping group kept") &&
         expect(slot8StoreKept && slot12LoadKept,
                "overlapping mixed-width slot accesses were not kept") &&
         expect(remainingLoads == 1,
                "clean slot load remained alongside overlapping load") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "split slot alloca remained after mixed-overlap test") &&
         verifyOk(module,
                  "module failed verifier after mixed-overlap split test");
}

bool testAddrSpaceCastNativeFrameIsNeverSplit() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-addrspacecast", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptr1Type = llvm::PointerType::get(context, 1);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "addrspacecast_split_sink");
  auto *fnType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "addrspacecast_frame",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(8));
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
  llvm::StoreInst *store0 =
      builder.CreateStore(llvm::ConstantInt::get(i64Type, 11), slot0);
  llvm::LoadInst *load0 =
      builder.CreateLoad(i64Type, slot0, "slot0.value");
  builder.CreateStore(load0, sink);

  llvm::AddrSpaceCastInst *cast = llvm::cast<llvm::AddrSpaceCastInst>(
      builder.CreateAddrSpaceCast(frame, ptr1Type, "frame.as1"));
  llvm::Value *slot1 = builder.CreateInBoundsGEP(
      i8Type, cast, llvm::ConstantInt::get(i64Type, 16), "slot1.ptr");
  llvm::StoreInst *store1 =
      builder.CreateStore(llvm::ConstantInt::get(i64Type, 22), slot1);
  llvm::LoadInst *load1 =
      builder.CreateLoad(i64Type, slot1, "slot1.value");
  builder.CreateStore(load1, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  const bool castKept =
      cast->getFunction() == function && cast->getOperand(0) == frame &&
      cast->getType()->isPointerTy() &&
      cast->getType()->getPointerAddressSpace() == 1;
  const bool as1AccessesKept =
      store1->getFunction() == function &&
      store1->getPointerAddressSpace() == 1 &&
      store1->getPointerOperand() == slot1 &&
      load1->getFunction() == function &&
      load1->getPointerAddressSpace() == 1 &&
      load1->getPointerOperand() == slot1;
  const bool nativeAccessesKept =
      store0->getFunction() == function &&
      store0->getPointerOperand() == slot0 &&
      load0->getFunction() == function &&
      load0->getPointerOperand() == slot0;
  return expect(summary.SplitNonEscapingSlots == 0,
                "addrspacecast frame was split") &&
         expect(summary.PromotedSplitSlots == 0,
                "addrspacecast frame slot was promoted") &&
         expect(castKept && as1AccessesKept,
                "addrspacecast frame pointer address space changed") &&
         expect(nativeAccessesKept,
                "addrspacecast frame original accesses were rewritten") &&
         expect(!hasNamedAlloca(*function, "stack_slot_"),
                "addrspacecast frame created a slot alloca") &&
         verifyOk(module,
                  "module failed verifier after addrspacecast split test");
}

bool testSelfStoringNativeFrameIsNeverSplit() {
  enum class SelfStoreKind { Pointer, Integer };
  auto runCase = [](SelfStoreKind kind) -> bool {
    llvm::LLVMContext context;
    const bool pointerStore = kind == SelfStoreKind::Pointer;
    llvm::Module module(pointerStore ? "stack-slot-split-self-store-ptr"
                                     : "stack-slot-split-self-store-int",
                        context);
    module.setDataLayout("e-p:64:64");
    attachTestAbi(module);
    auto *byteType = llvm::Type::getInt8Ty(context);
    auto *i64Type = llvm::Type::getInt64Ty(context);
    auto *sink64 = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "self_store_sink64");
    auto *fnType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *function = llvm::Function::Create(
        fnType, llvm::GlobalValue::ExternalLinkage,
        pointerStore ? "frame_self_store_ptr" : "frame_self_store_int",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(byteType, 32), nullptr, "notdec_stack.native");
    llvm::Value *slot0 = builder.CreateInBoundsGEP(
        byteType, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
    llvm::StoreInst *slot0Store =
        builder.CreateStore(llvm::ConstantInt::get(i64Type, 5), slot0);
    llvm::LoadInst *slot0Load =
        builder.CreateLoad(i64Type, slot0, "slot0.value");
    builder.CreateStore(slot0Load, sink64);
    llvm::Value *selfSlot = builder.CreateInBoundsGEP(
        byteType, frame, llvm::ConstantInt::get(i64Type, 16),
        "self.slot.ptr");
    if (pointerStore) {
      llvm::Value *derivedPtr = builder.CreateInBoundsGEP(
          byteType, frame, llvm::ConstantInt::get(i64Type, 24),
          "self.derived.ptr");
      builder.CreateStore(derivedPtr, selfSlot);
    } else {
      llvm::Value *frameInt =
          builder.CreatePtrToInt(frame, i64Type, "self.frame.int");
      builder.CreateStore(frameInt, selfSlot);
    }
    builder.CreateRetVoid();

    notdec::bin2llvm::NativeStackFrameCleanupOptions options;
    options.StackPointerRegister = "RSP";
    options.Registers = {"RSP"};
    auto summary =
        notdec::bin2llvm::runNativeStackFrameCleanup(module, options);
    const bool cleanSlotKept =
        slot0Store->getFunction() == function &&
        slot0Store->getPointerOperand() == slot0 &&
        slot0Load->getFunction() == function &&
        slot0Load->getPointerOperand() == slot0;
    return expect(summary.SplitNonEscapingSlots == 0,
                  pointerStore
                      ? "pointer self-store frame was split"
                      : "integer self-store frame was split") &&
           expect(summary.PromotedSplitSlots == 0,
                  pointerStore
                      ? "pointer self-store frame slot was promoted"
                      : "integer self-store frame slot was promoted") &&
           expect(cleanSlotKept,
                  pointerStore
                      ? "pointer self-store clean slot access was rewritten"
                      : "integer self-store clean slot access was rewritten") &&
           expect(!hasNamedAlloca(*function, "stack_slot_"),
                  pointerStore
                      ? "pointer self-store frame created a slot alloca"
                      : "integer self-store frame created a slot alloca") &&
           verifyOk(module,
                    pointerStore
                        ? "module failed verifier after pointer self-store test"
                        : "module failed verifier after integer self-store test");
  };
  bool ok = true;
  ok &= runCase(SelfStoreKind::Pointer);
  ok &= runCase(SelfStoreKind::Integer);
  return ok;
}

bool testAlignedNonEscapingFrameSlotSplitPreservesAlignment() {
  llvm::LLVMContext context;
  llvm::Module module("stack-slot-split-aligned-align32", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aligned_split_sink64");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aligned_split_sink32");
  auto *fnType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage, "aligned_split_align32",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.aligned");
  frame->setAlignment(llvm::Align(32));
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "slot0.ptr");
  llvm::Value *slot32 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 32), "slot32.ptr");
  builder.CreateAlignedStore(llvm::ConstantInt::get(i64Type, 11), slot0,
                             llvm::Align(32));
  llvm::LoadInst *slot0Load = builder.CreateAlignedLoad(
      i64Type, slot0, llvm::Align(32), "slot0.value");
  builder.CreateStore(slot0Load, sink64);
  builder.CreateAlignedStore(llvm::ConstantInt::get(i32Type, 22), slot32,
                             llvm::Align(32));
  llvm::LoadInst *slot32Load = builder.CreateAlignedLoad(
      i32Type, slot32, llvm::Align(32), "slot32.value");
  builder.CreateStore(slot32Load, sink32);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupSummary summary;
  notdec::bin2llvm::splitNonEscapingNativeStackSlotsForTest(
      *function, summary, /*PromoteSlots=*/false);

  llvm::AllocaInst *slot0Alloca = nullptr;
  llvm::AllocaInst *slot32Alloca = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
    if (alloca == nullptr) {
      continue;
    }
    if (alloca->getName() == "stack_slot_0") {
      slot0Alloca = alloca;
    } else if (alloca->getName() == "stack_slot_32") {
      slot32Alloca = alloca;
    }
  }
  const bool slotsCreated =
      slot0Alloca != nullptr && slot32Alloca != nullptr;
  const bool accessesRewritten =
      slotsCreated && slot0Load->getPointerOperand() == slot0Alloca &&
      slot32Load->getPointerOperand() == slot32Alloca &&
      slot0Alloca->getAllocatedType() == i64Type &&
      slot32Alloca->getAllocatedType() == i32Type;
  return expect(summary.SplitNonEscapingSlots == 2,
                "aligned non-escaping frame slots were not split") &&
         expect(summary.PromotedSplitSlots == 0,
                "non-promoting split unexpectedly promoted slots") &&
         expect(slotsCreated && accessesRewritten,
                "split aligned slot allocas or rewritten accesses missing") &&
         expect(slot0Alloca != nullptr &&
                    slot0Alloca->getAlign() >= llvm::Align(32),
                "stack_slot_0 alignment is below frame/access align 32") &&
         expect(slot32Alloca != nullptr &&
                    slot32Alloca->getAlign() >= llvm::Align(32),
                "stack_slot_32 alignment is below frame/access align 32") &&
         verifyOk(module,
                  "module failed verifier after aligned slot split test");
}

enum class AlignedRetAddrSaveVariant {
  Positive,
  TopSlotLoaded,
  CrossBlockTopSlotLoad,
  NonZeroOffset,
  TopSlotEscaped,
  AllocaEscaped,
  AllocaDynamicGepEscape,
  NativeFrameAlloca,
  CallBetweenSpAndRetLoad,
  CallBetweenRetLoadAndStore,
  TopSlotStoreBetweenRetLoadAndStore,
  SpLoadWrongWidth,
  StoreRspBeforeSpLoad,
  AdjacentTopSlotEscaped,
};

struct AlignedRetAddrSaveFixture {
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  llvm::AllocaInst *StackParamsLocal = nullptr;
  llvm::SmallVector<llvm::StoreInst *, 4> StackParamsStores;
  llvm::GlobalVariable *Rsp = nullptr;
  llvm::Value *LocalPtr = nullptr;
  llvm::Value *LocalIndexed = nullptr;
  llvm::Value *TopSlot = nullptr;
  llvm::LoadInst *RetLoad = nullptr;
  llvm::IntToPtrInst *RetPtr = nullptr;
  llvm::LoadInst *SpLoad = nullptr;
  llvm::StoreInst *LocalStore = nullptr;
  llvm::StoreInst *LocalDynamicStore = nullptr;
  llvm::StoreInst *TopStore = nullptr;
};

// Replicate the MOVAPS/DRAP prologue shape from FUN_29c9e0: an aligned frame
// whose offset-80 local buffer has both a ptrtoint escape and a dynamic GEP
// index, plus an entry-block copy of [RSP_entry + 0] into the frame's top
// pointer-width slot (offset 296).  The base instruction order follows the
// real IR: entry RSP load -> aligned alloca -> native_frame.keep -> local
// buffer operations -> inttoptr -> retLoad -> top-slot store.
AlignedRetAddrSaveFixture buildAlignedRetAddrSaveFixture(
    llvm::Module &module, AlignedRetAddrSaveVariant variant) {
  llvm::LLVMContext &context = module.getContext();
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);

  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aligned_retaddr_load_sink");
  auto *consumerType = llvm::FunctionType::get(voidType, {i64Type}, false);
  llvm::Function *consumer = llvm::Function::Create(
      consumerType, llvm::GlobalValue::ExternalLinkage,
      "aligned_escape_consumer", module);
  auto *keepType = llvm::FunctionType::get(voidType, {ptrType}, false);
  llvm::Function *keep = llvm::Function::Create(
      keepType, llvm::GlobalValue::ExternalLinkage,
      "notdec.register.native_frame.keep", module);

  auto *fnType = llvm::FunctionType::get(voidType, {i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::ExternalLinkage,
      "aligned_retaddr_save_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  function->getArg(0)->setName("idx");

  // Replicate the FUN_29c9e0 entry-block prefix inserted by
  // rewriteStackParamLoads: a local stack-parameter buffer initialized by
  // constant GEP stores before the entry RSP register load.
  llvm::AllocaInst *stackParamsLocal = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 40), nullptr, "stack_params.local");
  stackParamsLocal->setAlignment(llvm::Align(16));
  llvm::Value *paramsSlot0 = builder.CreateInBoundsGEP(
      i8Type, stackParamsLocal, llvm::ConstantInt::get(i64Type, 0),
      "stack_params.local.slot.ptr0");
  llvm::Value *paramsSlot1 = builder.CreateInBoundsGEP(
      i8Type, stackParamsLocal, llvm::ConstantInt::get(i64Type, 8),
      "stack_params.local.slot.ptr1");
  llvm::Value *paramsSlot24 = builder.CreateInBoundsGEP(
      i8Type, stackParamsLocal, llvm::ConstantInt::get(i64Type, 24),
      "stack_params.local.slot.ptr24");
  llvm::StoreInst *paramsStore0 =
      builder.CreateStore(function->getArg(0), paramsSlot0);
  llvm::StoreInst *paramsStore1 =
      builder.CreateStore(function->getArg(0), paramsSlot1);
  llvm::StoreInst *paramsStore24 =
      builder.CreateStore(function->getArg(0), paramsSlot24);

  if (variant == AlignedRetAddrSaveVariant::StoreRspBeforeSpLoad) {
    storeRegister(builder, rsp, llvm::ConstantInt::get(i64Type, 0x1000),
                  "RSP");
  }
  llvm::LoadInst *spLoad = nullptr;
  if (variant == AlignedRetAddrSaveVariant::SpLoadWrongWidth) {
    spLoad = builder.CreateLoad(llvm::Type::getInt32Ty(context), rsp,
                                "rsp.entry");
    spLoad->setMetadata(
        "notdec.register.access",
        registerAccessMetadata(context, "RSP", 4));
  } else {
    spLoad = loadRegister(builder, rsp, "RSP", "rsp.entry");
  }
  const bool nativeFrame = variant == AlignedRetAddrSaveVariant::NativeFrameAlloca;
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 304), nullptr,
      nativeFrame ? "notdec_stack.native" : "notdec_stack.aligned");
  frame->setAlignment(llvm::Align(32));
  builder.CreateCall(keep, {frame});

  llvm::Value *localPtr = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 80), "local.buffer");
  llvm::Value *localIndexed = builder.CreateInBoundsGEP(
      i8Type, localPtr, function->getArg(0), "local.indexed");
  llvm::StoreInst *localStore = builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), localPtr);
  llvm::Value *localEscapeInt =
      builder.CreatePtrToInt(localPtr, i64Type, "local.buffer.int");

  if (variant == AlignedRetAddrSaveVariant::CallBetweenSpAndRetLoad) {
    builder.CreateCall(consumer,
                       {llvm::ConstantInt::get(i64Type, 0)});
  }

  llvm::Value *topSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 296), "top.slot");

  llvm::Value *sourceValue = spLoad;
  if (variant == AlignedRetAddrSaveVariant::NonZeroOffset) {
    sourceValue = builder.CreateAdd(
        spLoad, llvm::ConstantInt::get(i64Type, 8), "rsp.plus8");
  }
  llvm::Value *sourcePtr =
      builder.CreateIntToPtr(sourceValue, ptrType, "retaddr.ptr");
  llvm::LoadInst *retLoad =
      builder.CreateLoad(i64Type, sourcePtr, "retaddr");

  if (variant == AlignedRetAddrSaveVariant::CallBetweenRetLoadAndStore) {
    builder.CreateCall(consumer,
                       {llvm::ConstantInt::get(i64Type, 0)});
  }
  if (variant ==
      AlignedRetAddrSaveVariant::TopSlotStoreBetweenRetLoadAndStore) {
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 0), topSlot);
  }
  llvm::StoreInst *topStore = builder.CreateStore(retLoad, topSlot);

  llvm::StoreInst *localDynamicStore = builder.CreateStore(
      llvm::ConstantInt::get(i8Type, 0x5a), localIndexed);
  builder.CreateCall(consumer, {localEscapeInt});

  if (variant == AlignedRetAddrSaveVariant::TopSlotLoaded) {
    llvm::LoadInst *topLoad =
        builder.CreateLoad(i64Type, topSlot, "top.slot.loaded");
    builder.CreateStore(topLoad, sink);
  }
  if (variant == AlignedRetAddrSaveVariant::TopSlotEscaped) {
    llvm::Value *topPtr = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 296),
        "top.escape.ptr");
    builder.CreateCall(
        consumer,
        {builder.CreatePtrToInt(topPtr, i64Type, "top.escape.int")});
  }
  if (variant == AlignedRetAddrSaveVariant::AdjacentTopSlotEscaped) {
    // topOffset - 4 (topSlot is at offset 296 for a 304-byte frame).
    llvm::Value *adjacentPtr = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 292),
        "adjacent.top.escape.ptr");
    builder.CreateCall(
        consumer,
        {builder.CreatePtrToInt(adjacentPtr, i64Type,
                                "adjacent.top.escape.int")});
  }
  if (variant == AlignedRetAddrSaveVariant::AllocaEscaped) {
    builder.CreateCall(
        consumer,
        {builder.CreatePtrToInt(frame, i64Type, "frame.escape.int")});
  }
  if (variant == AlignedRetAddrSaveVariant::AllocaDynamicGepEscape) {
    llvm::Value *frameDynamic = builder.CreateInBoundsGEP(
        i8Type, frame, function->getArg(0), "frame.dynamic");
    builder.CreateCall(
        consumer,
        {builder.CreatePtrToInt(frameDynamic, i64Type,
                                "frame.dynamic.int")});
  }
  if (variant == AlignedRetAddrSaveVariant::CrossBlockTopSlotLoad) {
    llvm::BasicBlock *topLoadBlock =
        llvm::BasicBlock::Create(context, "top.load.block", function);
    builder.CreateBr(topLoadBlock);
    builder.SetInsertPoint(topLoadBlock);
    llvm::LoadInst *topLoad = builder.CreateLoad(
        i64Type, topSlot, "top.slot.cross.block.loaded");
    builder.CreateStore(topLoad, sink);
    builder.CreateRetVoid();
  } else {
    builder.CreateRetVoid();
  }

  AlignedRetAddrSaveFixture result;
  result.Function = function;
  result.Frame = frame;
  result.StackParamsLocal = stackParamsLocal;
  result.StackParamsStores = {paramsStore0, paramsStore1, paramsStore24};
  result.Rsp = rsp;
  result.LocalPtr = localPtr;
  result.LocalIndexed = localIndexed;
  result.TopSlot = topSlot;
  result.RetLoad = retLoad;
  result.RetPtr = llvm::dyn_cast<llvm::IntToPtrInst>(sourcePtr);
  result.SpLoad = spLoad;
  result.LocalStore = localStore;
  result.LocalDynamicStore = localDynamicStore;
  result.TopStore = topStore;
  return result;
}

bool testAlignedFramePrologueReturnAddressSaveIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-aligned-retaddr-save", context);
  AlignedRetAddrSaveFixture fixture = buildAlignedRetAddrSaveFixture(
      module, AlignedRetAddrSaveVariant::Positive);
  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool topStoreRemains = false;
  bool localStoreRemains = false;
  bool localDynamicStoreRemains = false;
  bool stackParamsLocalPresent = false;
  bool stackParamsStoresRemain = true;
  unsigned loadCount = 0;
  unsigned intToPtrCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*fixture.Function)) {
    if (&inst == fixture.StackParamsLocal) {
      stackParamsLocalPresent = true;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      topStoreRemains |=
          store->getPointerOperand() == fixture.TopSlot &&
          llvm::isa<llvm::LoadInst>(store->getValueOperand());
      localStoreRemains |= store->getPointerOperand() == fixture.LocalPtr;
      localDynamicStoreRemains |=
          store->getPointerOperand() == fixture.LocalIndexed;
      continue;
    }
    if (llvm::isa<llvm::LoadInst>(&inst)) {
      ++loadCount;
      continue;
    }
    if (llvm::isa<llvm::IntToPtrInst>(&inst)) {
      ++intToPtrCount;
    }
  }
  for (llvm::StoreInst *paramsStore : fixture.StackParamsStores) {
    bool found = false;
    for (llvm::Instruction &inst : llvm::instructions(*fixture.Function)) {
      if (&inst != paramsStore) {
        continue;
      }
      found = true;
      auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
          paramsStore->getPointerOperand());
      stackParamsStoresRemain &=
          gep != nullptr &&
          gep->getPointerOperand() == fixture.StackParamsLocal;
      break;
    }
    stackParamsStoresRemain &= found;
  }
  return expect(!topStoreRemains,
                "aligned prologue return-address save was not removed") &&
         expect(localStoreRemains,
                "escaped offset-80 local store did not survive cleanup") &&
         expect(localDynamicStoreRemains,
                "escaped offset-80 dynamic-indexed local store was removed") &&
         expect(stackParamsLocalPresent &&
                    stackParamsStoresRemain,
                "stack_params.local initialization stores were affected") &&
         expect(loadCount == 0,
                "return-address or entry RSP load remained after cleanup") &&
         expect(intToPtrCount == 0,
                "dead inttoptr remained after return-address save cleanup") &&
         expect(fixture.Rsp->use_empty(),
                "dead @RSP register read was not cleaned up") &&
         expect(summary.StackAllocaStoresRemoved >= 1,
                "cleanup summary did not report the removed save store") &&
         expect(summary.EscapedFrameStoresKept >= 1,
                "cleanup summary did not report the kept escaped local store") &&
         verifyOk(module,
                  "module failed verifier after aligned retaddr save cleanup");
}

bool expectAlignedRetAddrSaveKept(llvm::StringRef moduleName,
                                  AlignedRetAddrSaveVariant variant,
                                  const char *message) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName.str(), context);
  AlignedRetAddrSaveFixture fixture =
      buildAlignedRetAddrSaveFixture(module, variant);
  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);
  bool topStoreRemains = false;
  for (llvm::Instruction &inst : llvm::instructions(*fixture.Function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand() == fixture.TopSlot &&
          llvm::isa<llvm::LoadInst>(store->getValueOperand())) {
        topStoreRemains = true;
      }
    }
  }
  return expect(topStoreRemains, message) &&
         expect(summary.EscapedFrameStoresKept >= 1,
                "negative case did not count the kept escaped store") &&
         verifyOk(module,
                  "module failed verifier after aligned retaddr save negative test");
}

bool testAlignedFramePrologueReturnAddressSaveNegativeCases() {
  bool ok = true;
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-loaded",
      AlignedRetAddrSaveVariant::TopSlotLoaded,
      "loaded top save slot must keep the prologue return-address store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-cross-block-loaded",
      AlignedRetAddrSaveVariant::CrossBlockTopSlotLoad,
      "cross-block top-slot load must keep the prologue return-address store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-rsp-plus8",
      AlignedRetAddrSaveVariant::NonZeroOffset,
      "non-zero [RSP_entry + 8] source must not be treated as return address");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-top-escape",
      AlignedRetAddrSaveVariant::TopSlotEscaped,
      "escaping the top save slot pointer must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-alloca-escape",
      AlignedRetAddrSaveVariant::AllocaEscaped,
      "escaping the whole aligned frame must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-alloca-dynamic-gep",
      AlignedRetAddrSaveVariant::AllocaDynamicGepEscape,
      "dynamic GEP straight from the aligned frame must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-native-retaddr-save",
      AlignedRetAddrSaveVariant::NativeFrameAlloca,
      "plain native frame must not match the aligned-frame return-address save");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-call-before-retload",
      AlignedRetAddrSaveVariant::CallBetweenSpAndRetLoad,
      "ordinary call between spLoad and retLoad must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-call-after-retload",
      AlignedRetAddrSaveVariant::CallBetweenRetLoadAndStore,
      "ordinary call between retLoad and top-slot store must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-top-store-after-retload",
      AlignedRetAddrSaveVariant::TopSlotStoreBetweenRetLoadAndStore,
      "top-slot store between retLoad and save store must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-sp-load-wrong-width",
      AlignedRetAddrSaveVariant::SpLoadWrongWidth,
      "non-pointer-width entry RSP load must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-store-rsp-before-sp-load",
      AlignedRetAddrSaveVariant::StoreRspBeforeSpLoad,
      "store to @RSP before the entry RSP load must keep the save store");
  ok &= expectAlignedRetAddrSaveKept(
      "summary-ssa-aligned-retaddr-adjacent-top-escape",
      AlignedRetAddrSaveVariant::AdjacentTopSlotEscaped,
      "ptrtoint escape at topOffset - 4 must keep the save store");
  return ok;
}

// 正例：单地址空间函数中，循环出口派生的 >70 层全 AS0 add/xor/shl 算术链
// 作为动态 load 地址。旧递归 64 层截断会把该链误判为跨地址空间派生；迭代
// 检查与 functionUsesOnlyAddressSpace 必须让 raw_sp 孤儿清理成功删除序言
// canary store 与 FS_OFFSET load。
bool testSingleAddressSpaceDeepArithmeticChainCanaryCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-deep-single-as-canary", context);
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.DynamicLocalArrayLoad = true;
  options.DeepExitArithmeticDepth = 80;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "deep_single_as_canary", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(
      summary.CanaryChecksRemoved == 0,
      "deep single-AS chain cleanup unexpectedly removed a canary check");
  ok &= expect(
      summary.OrphanStoresRemoved == 1,
      "deep single-AS chain cleanup did not remove the canary store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) ==
                   nullptr,
               "deep single-AS chain kept the canary store");
  ok &= expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "deep single-AS chain kept the FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "deep single-AS chain removed the live dynamic load");
  return ok &&
         verifyOk(module,
                  "module failed verifier after deep single-AS canary test");
}

// 负例：同样的 >70 层循环出口算术链中混入
// addrspacecast ptr addrspace(0) to ptr addrspace(1) 的 ptrtoint
// 后，iterative 地址空间检查必须严格拒绝跨 AS 派生，保守保留 canary store
// 与 FS_OFFSET load。
bool testMultiAddressSpaceDeepArithmeticChainKeepsCanaryStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-deep-multi-as-canary", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  StackClashOrphanOptions options;
  options.IntegerOnlyProbe = true;
  options.DynamicLocalArrayLoad = true;
  options.DeepExitArithmeticDepth = 80;
  options.DeepChainCrossAddressSpace = true;
  StackClashOrphanFixture fixture = createStackClashOrphanCanaryFunction(
      module, "deep_multi_as_canary", options);
  fixture.Function->setMetadata(
      "notdec.canary.check_removed",
      makeCanaryCheckRemovedRawSpMetadata(context));

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(
      summary.CanaryChecksRemoved == 0,
      "deep multi-AS chain cleanup unexpectedly removed a canary check");
  ok &= expect(
      summary.OrphanStoresRemoved == 0,
      "deep multi-AS chain cleanup reported orphan removal");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.CanaryStore) != nullptr,
      "deep multi-AS chain erased the canary store");
  ok &= expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
               "deep multi-AS chain lost the FS_OFFSET load");
  ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.LiveLoad) !=
                   nullptr,
               "deep multi-AS chain removed the live dynamic load");
  return ok &&
         verifyOk(module,
                  "module failed verifier after deep multi-AS canary test");
}

// 直接单测共享地址空间/keep 工具：单 AS 深链正例、ptr addrspace(1)
// 参数、addrspacecast 指令与 ConstantExpr 负例、native_frame.keep 识别。
bool testNativeFrameAddressSpaceUtilities() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  llvm::Module module("native-frame-address-space-utils", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptr0 = llvm::PointerType::get(context, 0);
  llvm::PointerType *ptr1 = llvm::PointerType::get(context, 1);
  bool ok = true;

  llvm::Function *singleAs = llvm::Function::Create(
      llvm::FunctionType::get(i64Type, {ptr0, i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_single_as", module);
  llvm::Value *deepChain = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", singleAs));
    llvm::Value *loaded =
        builder.CreateLoad(i64Type, singleAs->getArg(0), "p.load");
    llvm::Value *chain =
        builder.CreatePtrToInt(singleAs->getArg(0), i64Type, "p.int");
    chain = builder.CreateXor(chain, loaded, "chain.base");
    for (unsigned i = 0; i < 72; ++i) {
      switch (i % 3) {
      case 0:
        chain = builder.CreateAdd(
            chain, llvm::ConstantInt::get(i64Type, i + 1), "chain.add");
        break;
      case 1:
        chain = builder.CreateXor(
            chain,
            llvm::ConstantInt::get(
                i64Type, ((i + 1) * 0x9e3779b1ULL) & 0xffffffffULL),
            "chain.xor");
        break;
      default:
        chain = builder.CreateShl(
            chain, llvm::ConstantInt::get(i64Type, 1), "chain.shl");
        break;
      }
    }
    deepChain = chain;
    builder.CreateRet(chain);
  }
  ok &= expect(functionUsesOnlyAddressSpace(*singleAs, 0),
               "single-AS function was not accepted for AS0");
  ok &= expect(!functionUsesOnlyAddressSpace(*singleAs, 1),
               "single-AS function was accepted for AS1");
  ok &= expect(valueExpressionStaysInAddressSpace(deepChain, 0),
               "deep AS0 arithmetic chain was rejected");
  ok &= expect(!valueExpressionStaysInAddressSpace(deepChain, 1),
               "deep AS0 arithmetic chain was accepted for AS1");
  ok &= expect(!valueExpressionStaysInAddressSpace(nullptr, 0),
               "null value expression was accepted");

  llvm::Function *as1ArgFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr1}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_as1_arg", module);
  llvm::IRBuilder<> as1Builder(
      llvm::BasicBlock::Create(context, "entry", as1ArgFn));
  as1Builder.CreateRetVoid();
  ok &= expect(!functionUsesOnlyAddressSpace(*as1ArgFn, 0),
               "ptr addrspace(1) argument was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*as1ArgFn, 1),
               "all-AS1 function was rejected for AS1");

  llvm::Function *castFn = llvm::Function::Create(
      llvm::FunctionType::get(ptr1, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_as_cast", module);
  llvm::Value *as1Cast = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", castFn));
    as1Cast = builder.CreateAddrSpaceCast(castFn->getArg(0), ptr1, "as.cast");
    builder.CreateRet(as1Cast);
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*castFn, 0),
               "function with addrspacecast was accepted for AS0");
  ok &= expect(!functionUsesOnlyAddressSpace(*castFn, 1),
               "function with addrspacecast was accepted for AS1");
  ok &= expect(!valueExpressionStaysInAddressSpace(as1Cast, 0),
               "addrspacecast was accepted in source AS0");
  ok &= expect(!valueExpressionStaysInAddressSpace(as1Cast, 1),
               "addrspacecast was accepted in destination AS1");

  auto *globalAs0 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "utils_global_as0");
  llvm::Constant *as1ConstantExpr =
      llvm::ConstantExpr::getAddrSpaceCast(globalAs0, ptr1);
  ok &= expect(llvm::isa<llvm::ConstantExpr>(as1ConstantExpr),
               "AS1 addrspacecast constant did not remain a ConstantExpr");
  ok &= expect(!valueExpressionStaysInAddressSpace(as1ConstantExpr, 0),
               "addrspacecast ConstantExpr was accepted in AS0");
  ok &= expect(!valueExpressionStaysInAddressSpace(as1ConstantExpr, 1),
               "addrspacecast ConstantExpr was accepted in AS1");
  llvm::Function *constExprFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_const_expr", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", constExprFn));
    builder.CreateStore(llvm::ConstantInt::get(i8Type, 0), as1ConstantExpr);
    builder.CreateRetVoid();
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*constExprFn, 0),
               "function with AS1 ConstantExpr was accepted for AS0");
  ok &= expect(!functionUsesOnlyAddressSpace(*constExprFn, 1),
               "function with addrspacecast ConstantExpr was accepted for AS1");

  // 嵌套 Struct / Array / Vector / FunctionType 中的 ptr addrspace(1) 必须
  // 被递归检查到。
  llvm::StructType *nestedAs1Struct = llvm::StructType::get(
      context, {i8Type, llvm::ArrayType::get(ptr1, 2),
                llvm::FixedVectorType::get(ptr1, 2),
                llvm::StructType::get(
                    context, llvm::ArrayRef<llvm::Type *>{ptr1})});
  llvm::Function *nestedAs1Fn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {nestedAs1Struct}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_nested_as1", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", nestedAs1Fn));
    builder.CreateRetVoid();
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*nestedAs1Fn, 0),
               "nested AS1 aggregate argument was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*nestedAs1Fn, 1),
               "all-AS1 nested aggregate function was rejected for AS1");
  llvm::Function *as1FunctionTypeFn = llvm::Function::Create(
      llvm::FunctionType::get(ptr1, {i8Type}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_as1_function_type",
      module);
  ok &= expect(!functionUsesOnlyAddressSpace(*as1FunctionTypeFn, 0),
               "AS1 FunctionType return was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*as1FunctionTypeFn, 1),
               "all-AS1 FunctionType function was rejected for AS1");

  llvm::Function *as1AllocaFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_as1_alloca", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", as1AllocaFn));
    builder.CreateAlloca(i8Type, /*AddrSpace=*/1, nullptr, "as1.alloca");
    builder.CreateRetVoid();
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*as1AllocaFn, 0),
               "AS1 alloca was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*as1AllocaFn, 1),
               "all-AS1 alloca function was rejected for AS1");

  // 指令内嵌非值类型（alloca 的 allocatedType、GEP 的 sourceElementType）中
  // 的 ptr addrspace(1) 也必须检查，即使指令结果本身是 AS0 指针。
  llvm::Function *embeddedAllocaFn = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_embedded_alloca_type",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", embeddedAllocaFn));
    llvm::AllocaInst *as1ElementAlloca = builder.CreateAlloca(
        ptr1, /*AddrSpace=*/0, nullptr, "alloca.as1.elem");
    builder.CreateRet(as1ElementAlloca);
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*embeddedAllocaFn, 0),
               "alloca ptr addrspace(1) was accepted for AS0");
  llvm::Function *embeddedGepFn = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {ptr0, i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_embedded_gep_type",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", embeddedGepFn));
    llvm::Value *as1ElementGep = builder.CreateGEP(
        ptr1, embeddedGepFn->getArg(0),
        llvm::ConstantInt::get(i64Type, 1), "gep.as1.elem");
    builder.CreateRet(as1ElementGep);
  }
  ok &= expect(
      !functionUsesOnlyAddressSpace(*embeddedGepFn, 0),
      "GEP with ptr addrspace(1) source element type was accepted for AS0");
  auto *gepBaseGlobal = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8Type, 0), "utils_embedded_gep_base");
  llvm::Constant *as1ElementConstantGep =
      llvm::ConstantExpr::getGetElementPtr(
          ptr1, gepBaseGlobal, llvm::ConstantInt::get(i64Type, 1));
  llvm::Function *embeddedConstantGepFn = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_embedded_constant_gep_type",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", embeddedConstantGepFn));
    builder.CreateRet(as1ElementConstantGep);
  }
  ok &= expect(
      !functionUsesOnlyAddressSpace(*embeddedConstantGepFn, 0),
      "ConstantExpr GEP with ptr addrspace(1) source element type was "
      "accepted for AS0");

  // 引用 ptr addrspace(1) 全局变量（无论全局对象位于 AS1 还是其值类型为
  // ptr addrspace(1)）都必须拒绝 AS0。
  auto *globalInAs1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "utils_global_in_as1", nullptr, llvm::GlobalVariable::NotThreadLocal,
      /*AddressSpace=*/1);
  llvm::Function *as1GlobalOperandFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_as1_global_operand",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", as1GlobalOperandFn));
    builder.CreateLoad(i8Type, globalInAs1);
    builder.CreateRetVoid();
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*as1GlobalOperandFn, 0),
               "load from AS1 global was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*as1GlobalOperandFn, 1),
               "all-AS1 global function was rejected for AS1");
  auto *globalValueAs1 = new llvm::GlobalVariable(
      module, ptr1, false, llvm::GlobalValue::ExternalLinkage,
      llvm::ConstantPointerNull::get(ptr1), "utils_global_value_as1",
      nullptr, llvm::GlobalVariable::NotThreadLocal, /*AddressSpace=*/1);
  llvm::Function *as1GlobalValueFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_as1_global_value", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", as1GlobalValueFn));
    builder.CreateLoad(ptr1, globalValueAs1);
    builder.CreateRetVoid();
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*as1GlobalValueFn, 0),
               "load of ptr addrspace(1) global value was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*as1GlobalValueFn, 1),
               "all-AS1 global value function was rejected for AS1");

  // 跨 AS GlobalAlias：aliasee 里的 addrspacecast (ptr addrspace(1) @g1 to
  // ptr) 必须被捕获，函数体仅 ret ptr @a。
  llvm::GlobalVariable *aliasTargetAs1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8Type, 0), "utils_alias_target_as1", nullptr,
      llvm::GlobalVariable::NotThreadLocal, /*AddressSpace=*/1);
  llvm::Constant *aliasAs1ToAs0 =
      llvm::ConstantExpr::getAddrSpaceCast(aliasTargetAs1, ptr0);
  llvm::GlobalAlias *crossAsAlias = llvm::GlobalAlias::create(
      i8Type, /*AddressSpace=*/0, llvm::GlobalValue::InternalLinkage,
      "utils_cross_as_alias", aliasAs1ToAs0, &module);
  llvm::Function *crossAsAliasFn = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_cross_as_alias_ret", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", crossAsAliasFn));
    builder.CreateRet(crossAsAlias);
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*crossAsAliasFn, 0),
               "function returning cross-AS GlobalAlias was accepted for AS0");

  // 全局初始化器隐藏 AddrSpaceCast：@g = global ptr addrspacecast
  // (ptr addrspace(1) @g1 to ptr)，函数 load ptr, ptr @g。
  llvm::GlobalVariable *hiddenInitTargetAs1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8Type, 0), "utils_hidden_init_target_as1",
      nullptr, llvm::GlobalVariable::NotThreadLocal, /*AddressSpace=*/1);
  llvm::Constant *hiddenInitCast =
      llvm::ConstantExpr::getAddrSpaceCast(hiddenInitTargetAs1, ptr0);
  auto *hiddenCastGlobal = new llvm::GlobalVariable(
      module, ptr0, false, llvm::GlobalValue::InternalLinkage, hiddenInitCast,
      "utils_hidden_cast_global");
  llvm::Function *hiddenCastGlobalFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_hidden_cast_global_load",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", hiddenCastGlobalFn));
    builder.CreateLoad(ptr0, hiddenCastGlobal);
    builder.CreateRetVoid();
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*hiddenCastGlobalFn, 0),
               "global initializer hidden addrspacecast was accepted for AS0");

  // 全局 ValueType 含非目标 AS：@g = global [1 x ptr addrspace(1)]
  // zeroinitializer，函数仅取 @g 地址。
  llvm::ArrayType *as1PointerArrayType = llvm::ArrayType::get(ptr1, 1);
  llvm::Constant *as1PointerArrayInit =
      llvm::ConstantAggregateZero::get(as1PointerArrayType);
  auto *valueTypeAs1Global = new llvm::GlobalVariable(
      module, as1PointerArrayType, false, llvm::GlobalValue::InternalLinkage,
      as1PointerArrayInit, "utils_global_value_type_as1");
  llvm::Function *valueTypeAs1Fn = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_global_value_type_as1_ret",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", valueTypeAs1Fn));
    builder.CreateRet(valueTypeAs1Global);
  }
  ok &= expect(!functionUsesOnlyAddressSpace(*valueTypeAs1Fn, 0),
               "global with AS1 pointer ValueType was accepted for AS0");

  // 超大 AS0 常量查找表（ConstantDataArray / ConstantArray）不应被沿
  // GlobalVariable 初始化器爬进预算，单 AS 函数必须仍返回 true。
  std::string hugeString(20000, 'A');
  llvm::Constant *hugeDataArray =
      llvm::ConstantDataArray::getString(context, hugeString);
  auto *hugeDataGlobal = new llvm::GlobalVariable(
      module, hugeDataArray->getType(), true,
      llvm::GlobalValue::InternalLinkage, hugeDataArray,
      "utils_huge_data_lookup");
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  std::vector<llvm::Constant *> hugeElements;
  hugeElements.reserve(20000);
  for (unsigned i = 0; i < 20000; ++i) {
    hugeElements.push_back(llvm::ConstantInt::get(i32Type, i));
  }
  llvm::ArrayType *hugeArrayType =
      llvm::ArrayType::get(i32Type, hugeElements.size());
  llvm::Constant *hugeConstantArray =
      llvm::ConstantArray::get(hugeArrayType, hugeElements);
  auto *hugeArrayGlobal = new llvm::GlobalVariable(
      module, hugeArrayType, true, llvm::GlobalValue::InternalLinkage,
      hugeConstantArray, "utils_huge_array_lookup");
  llvm::Function *hugeLookupFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_huge_lookup_user", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", hugeLookupFn));
    builder.CreateLoad(i8Type, hugeDataGlobal);
    builder.CreateLoad(i32Type, hugeArrayGlobal);
    builder.CreateRetVoid();
  }
  ok &= expect(functionUsesOnlyAddressSpace(*hugeLookupFn, 0),
               "single-AS function with huge AS0 lookup tables was rejected");

  // 超过 16384 条指令但只引用少量常量表达式的单 AS 函数也不应误触预算。
  llvm::Function *hugeInstructionFn = llvm::Function::Create(
      llvm::FunctionType::get(i64Type, {i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_huge_instruction_user",
      module);
  {
    llvm::IRBuilder<> builder(llvm::BasicBlock::Create(
        context, "entry", hugeInstructionFn));
    llvm::Value *accumulator = hugeInstructionFn->getArg(0);
    for (unsigned i = 0; i < 17000; ++i) {
      accumulator = builder.CreateAdd(
          accumulator, llvm::ConstantInt::get(i64Type, 17), "huge.add");
    }
    builder.CreateRet(accumulator);
  }
  ok &= expect(functionUsesOnlyAddressSpace(*hugeInstructionFn, 0),
               "single-AS function with >16384 instructions was rejected");

  llvm::Function *keepIntrinsic = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, NativeFrameKeepIntrinsicName,
      module);
  llvm::Function *otherFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_other_callee", module);
  llvm::Function *keepCaller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_keep_caller", module);
  llvm::CallInst *keepCall = nullptr;
  llvm::CallInst *otherCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", keepCaller));
    keepCall = builder.CreateCall(
        keepIntrinsic, {llvm::ConstantPointerNull::get(ptr0)});
    otherCall = builder.CreateCall(otherFn);
    builder.CreateRetVoid();
  }
  ok &= expect(isNativeFrameKeepIntrinsicName(NativeFrameKeepIntrinsicName),
               "native_frame.keep intrinsic name was not recognized");
  ok &= expect(!isNativeFrameKeepIntrinsicName("utils_other_callee"),
               "unrelated intrinsic name was recognized as keep");
  ok &= expect(isNativeFrameKeepCall(*keepCall),
               "native_frame.keep call was not recognized");
  ok &= expect(!isNativeFrameKeepCall(*otherCall),
               "ordinary call was recognized as native_frame.keep");
  llvm::Function *indirectCaller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_indirect_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", indirectCaller));
    indirectCall = builder.CreateCall(
        llvm::FunctionType::get(voidType, {}, false),
        indirectCaller->getArg(0));
    builder.CreateRetVoid();
  }
  ok &= expect(!isNativeFrameKeepCall(*indirectCall),
               "indirect call was recognized as native_frame.keep");
  return ok && verifyOk(
                   module,
                   "module failed verifier after native frame utility test");
}

// 负例：无指针值类型（i64）全局初始化器中隐藏 addrspacecast。
// @g = global i64 ptrtoint (ptr addrspacecast (ptr addrspace(1) @g1 to ptr) to i64)
// 函数仅 load i64, ptr @g 仍必须被拒绝为跨地址空间。
bool testHiddenAddrSpaceCastInNonPointerGlobalInitializer() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  llvm::Module module("native-frame-as-hidden-int-init", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptr0 = llvm::PointerType::get(context, 0);
  auto *targetAs1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8Type, 0), "utils_hidden_i64_target_as1",
      nullptr, llvm::GlobalVariable::NotThreadLocal, /*AddressSpace=*/1);
  llvm::Constant *castToAs0 =
      llvm::ConstantExpr::getAddrSpaceCast(targetAs1, ptr0);
  llvm::Constant *ptrToIntExpr =
      llvm::ConstantExpr::getPtrToInt(castToAs0, i64Type);
  auto *hiddenInitGlobal = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::InternalLinkage,
      ptrToIntExpr, "utils_hidden_i64_initializer");
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage,
      "utils_hidden_i64_initializer_user", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    builder.CreateLoad(i64Type, hiddenInitGlobal);
    builder.CreateRetVoid();
  }
  bool ok = expect(!functionUsesOnlyAddressSpace(*function, 0),
                   "i64 global initializer hidden addrspacecast was accepted "
                   "for AS0");
  return ok && verifyOk(module,
                        "module failed verifier after hidden int init test");
}

// 负例：GlobalIFunc resolver 中隐藏 addrspacecast。
// @ifunc = ifunc ptr (), ptr addrspacecast (ptr addrspace(1) @resolver to ptr)
bool testGlobalIFuncResolverHiddenAddrSpaceCast() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  llvm::Module module("native-frame-as-ifunc-resolver", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  llvm::PointerType *ptr0 = llvm::PointerType::get(context, 0);
  llvm::PointerType *ptr1 = llvm::PointerType::get(context, 1);
  llvm::Function *resolverAs1 = llvm::Function::Create(
      llvm::FunctionType::get(ptr1, {}, false),
      llvm::GlobalValue::ExternalLinkage, /*AddrSpace=*/1,
      "utils_ifunc_resolver_as1", &module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", resolverAs1));
    builder.CreateRet(llvm::ConstantPointerNull::get(ptr1));
  }
  llvm::Constant *resolverCast =
      llvm::ConstantExpr::getAddrSpaceCast(resolverAs1, ptr0);
  llvm::GlobalIFunc *ifunc = llvm::GlobalIFunc::create(
      ptr0, /*AddressSpace=*/0, llvm::GlobalValue::InternalLinkage,
      "utils_ifunc_cross_as", resolverCast, &module);
  llvm::Function *ifuncUser = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_ifunc_cross_as_user",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", ifuncUser));
    builder.CreateRet(ifunc);
  }
  bool ok = expect(!functionUsesOnlyAddressSpace(*ifuncUser, 0),
                   "GlobalIFunc resolver hidden addrspacecast was accepted "
                   "for AS0");

  llvm::Function *resolverAs0 = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_ifunc_resolver_as0", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", resolverAs0));
    builder.CreateRet(llvm::ConstantPointerNull::get(ptr0));
  }
  llvm::GlobalIFunc *sameAsIFunc = llvm::GlobalIFunc::create(
      ptr0, /*AddressSpace=*/0, llvm::GlobalValue::InternalLinkage,
      "utils_ifunc_same_as", resolverAs0, &module);
  llvm::Function *sameAsUser = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_ifunc_same_as_user", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", sameAsUser));
    builder.CreateRet(sameAsIFunc);
  }
  ok &= expect(functionUsesOnlyAddressSpace(*sameAsUser, 0),
               "same-AS GlobalIFunc was rejected for AS0");
  return ok && verifyOk(module,
                        "module failed verifier after GlobalIFunc AS test");
}

// 负例：call 的 byval(%S) 属性类型含 ptr addrspace(1)；正例：同形
// byval(%S0) 仅含 ptr（AS0）必须接受。同时覆盖函数入口属性检查。
bool testTypedAttributeContainsForeignAddressSpace() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  llvm::Module module("native-frame-as-typed-attribute", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptr0 = llvm::PointerType::get(context, 0);
  llvm::PointerType *ptr1 = llvm::PointerType::get(context, 1);
  llvm::StructType *structAs1 = llvm::StructType::create(
      context, llvm::ArrayRef<llvm::Type *>{ptr1}, "utils_attr_struct_as1");
  llvm::StructType *structAs0 = llvm::StructType::create(
      context, llvm::ArrayRef<llvm::Type *>{ptr0}, "utils_attr_struct_as0");
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_byval_callee", module);
  llvm::Attribute byValAs1 =
      llvm::Attribute::getWithByValType(context, structAs1);
  llvm::Attribute byValAs0 =
      llvm::Attribute::getWithByValType(context, structAs0);

  llvm::Function *callAs1User = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_byval_as1_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callAs1User));
    llvm::CallInst *call =
        builder.CreateCall(callee, {callAs1User->getArg(0)});
    call->addParamAttr(0, byValAs1);
    builder.CreateRetVoid();
  }
  llvm::Function *callAs0User = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_byval_as0_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callAs0User));
    llvm::CallInst *call =
        builder.CreateCall(callee, {callAs0User->getArg(0)});
    call->addParamAttr(0, byValAs0);
    builder.CreateRetVoid();
  }
  llvm::Function *entryAttrAs1 = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_entry_byval_as1", module);
  entryAttrAs1->addParamAttr(0, byValAs1);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", entryAttrAs1));
    builder.CreateRetVoid();
  }
  llvm::Function *entryAttrAs0 = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage, "utils_entry_byval_as0", module);
  entryAttrAs0->addParamAttr(0, byValAs0);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", entryAttrAs0));
    builder.CreateRetVoid();
  }

  bool ok = expect(!functionUsesOnlyAddressSpace(*callAs1User, 0),
                   "call byval(%S) with AS1 field was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*callAs0User, 0),
               "call byval(%S0) with AS0 field was rejected for AS0");
  ok &= expect(!functionUsesOnlyAddressSpace(*entryAttrAs1, 0),
               "entry byval(%S) with AS1 field was accepted for AS0");
  ok &= expect(functionUsesOnlyAddressSpace(*entryAttrAs0, 0),
               "entry byval(%S0) with AS0 field was rejected for AS0");
  return ok && verifyOk(module,
                        "module failed verifier after typed attribute test");
}

// 负例：ConstantStruct 嵌套 ConstantExpr::AddrSpaceCast 作为 store 指令
// 操作数（结构体类型自身只含 AS0 ptr）。正例：同 AS 的 alloca ptr / gep ptr
// 与无 cast 常量结构 store 必须接受。
bool testNestedConstantStructHiddenAddrSpaceCast() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  llvm::Module module("native-frame-as-nested-constant-struct", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  attachTestAbi(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptr0 = llvm::PointerType::get(context, 0);
  llvm::StructType *nestedType = llvm::StructType::create(
      context, llvm::ArrayRef<llvm::Type *>{ptr0, i64Type},
      "utils_nested_ptr_struct");
  auto *baseAs0 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8Type, 0), "utils_nested_base_as0");
  auto *baseAs1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8Type, 0), "utils_nested_base_as1", nullptr,
      llvm::GlobalVariable::NotThreadLocal, /*AddressSpace=*/1);
  llvm::Constant *nestedCast =
      llvm::ConstantExpr::getAddrSpaceCast(baseAs1, ptr0);
  llvm::Constant *negativeStruct = llvm::ConstantStruct::get(
      nestedType,
      llvm::ArrayRef<llvm::Constant *>{
          nestedCast, llvm::ConstantInt::get(i64Type, 0)});
  llvm::Function *negativeFn = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage,
      "utils_nested_struct_hidden_cast", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", negativeFn));
    builder.CreateStore(negativeStruct, negativeFn->getArg(0));
    builder.CreateRetVoid();
  }
  bool ok = expect(!functionUsesOnlyAddressSpace(*negativeFn, 0),
                   "ConstantStruct nested addrspacecast operand was accepted "
                   "for AS0");

  llvm::Constant *positiveStruct = llvm::ConstantStruct::get(
      nestedType,
      llvm::ArrayRef<llvm::Constant *>{
          baseAs0, llvm::ConstantInt::get(i64Type, 0)});
  llvm::Function *positiveFn = llvm::Function::Create(
      llvm::FunctionType::get(ptr0, {ptr0}, false),
      llvm::GlobalValue::ExternalLinkage,
      "utils_nested_struct_same_as", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", positiveFn));
    builder.CreateAlloca(ptr0, nullptr, "ptr.alloca");
    llvm::Value *gep = builder.CreateGEP(
        ptr0, positiveFn->getArg(0), llvm::ConstantInt::get(i64Type, 1),
        "ptr.gep");
    builder.CreateStore(positiveStruct, positiveFn->getArg(0));
    builder.CreateRet(gep);
  }
  ok &= expect(functionUsesOnlyAddressSpace(*positiveFn, 0),
               "same-AS alloca ptr / gep ptr positive control was rejected");
  return ok && verifyOk(module,
                        "module failed verifier after nested ConstantStruct "
                        "address-space test");
}

struct CanaryDummyPopGlobals {
  llvm::GlobalVariable *FsOffset = nullptr;
  llvm::GlobalVariable *Rsp = nullptr;
  llvm::GlobalVariable *Rdx = nullptr;
  llvm::GlobalVariable *Rcx = nullptr;
  llvm::GlobalVariable *Rax = nullptr;
  llvm::GlobalVariable *Rbx = nullptr;
  llvm::Function *StackChkFail = nullptr;
  llvm::Function *VarArgCallee = nullptr;
  llvm::Function *EscapeCallee = nullptr;
  llvm::Function *PopRegSinkCallee = nullptr;
  llvm::GlobalVariable *OrdinarySink = nullptr;
  llvm::GlobalVariable *ReadSink = nullptr;
};

void attachFullSysVTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__full_sysv_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  for (llvm::StringRef name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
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
  for (llvm::StringRef name :
       {"RAX", "RCX", "RDX", "RSI", "RDI", "R8", "R9", "R10", "R11"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name.str();
    abi.Effects.push_back(killed);
  }
  for (llvm::StringRef name : {"RBX", "RBP", "R12", "R13", "R14", "R15"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name.str();
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

CanaryDummyPopGlobals createCanaryDummyPopGlobals(llvm::Module &module) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  CanaryDummyPopGlobals globals;
  globals.FsOffset = createRegisterGlobal(module, "FS_OFFSET");
  globals.Rsp = createRegisterGlobal(module, "RSP");
  globals.Rdx = createRegisterGlobal(module, "RDX");
  globals.Rcx = createRegisterGlobal(module, "RCX");
  globals.Rax = createRegisterGlobal(module, "RAX");
  globals.Rbx = createRegisterGlobal(module, "RBX");
  globals.StackChkFail = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "__stack_chk_fail", module);
  globals.VarArgCallee = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, true),
      llvm::GlobalValue::ExternalLinkage, "vararg_callee", module);
  globals.EscapeCallee = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "escape_callee", module);
  globals.PopRegSinkCallee = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "pop_reg_sink", module);
  globals.OrdinarySink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dummy_pop_ordinary_sink");
  globals.ReadSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dummy_pop_read_sink");
  return globals;
}

struct DummyCanaryPopBuildOptions {
  const char *Name = nullptr;
  bool UseTailCall = true;
  bool MaskedSavedCompare = false;
  bool OrdinaryInstAfterTailCall = false;
  bool SecondPredecessor = false;
  bool CommonRetExtraPredecessor = false;
  bool AddPseudoprobe = false;
  bool PopRdxBeforeCanary = true;
  bool PopRbxAfter = true;
  bool AddRspReclaim = true;
  bool NestedNegativeRspReclaim = false;
  bool NonRegStoreBeforeCanaryPop = false;
  bool NonRegStoreInCheckBlockAfterSavedLoad = false;
  bool ReadCanaryPopRegAfterPop = false;
  bool OverwriteCanaryPopRegAfterPop = false;
  bool AppendPartialWriteToPopReg = false;
  bool AppendAtomicRmwOnPopReg = false;
  bool TailCallTakesPopRegPointer = false;
  bool SharedGepWithExtraLoad = false;
  llvm::GlobalVariable *CanaryPopReg = nullptr;
};

struct DummyCanaryPopFixture {
  llvm::Function *Function = nullptr;
  llvm::BasicBlock *Success = nullptr;
  llvm::BasicBlock *CommonRet = nullptr;
  llvm::StoreInst *PrologueSave = nullptr;
  llvm::LoadInst *CanaryPopLoad = nullptr;
  llvm::StoreInst *CanaryPopStore = nullptr;
  llvm::Value *SharedCanaryPopPtr = nullptr;
  llvm::LoadInst *ExtraSharedGepLoad = nullptr;
  llvm::StoreInst *ExtraSharedGepStore = nullptr;
  llvm::StoreInst *PopRegOverwriteStore = nullptr;
  llvm::LoadInst *PopRdxLoad = nullptr;
  llvm::StoreInst *PopRdxStore = nullptr;
  llvm::LoadInst *PopRbxLoad = nullptr;
  llvm::StoreInst *PopRbxStore = nullptr;
  llvm::LoadInst *RspLoad = nullptr;
  llvm::Value *RspAdd = nullptr;
  llvm::StoreInst *RspStore = nullptr;
  llvm::CallInst *TailCall = nullptr;
  llvm::CallInst *PartialWriteCall = nullptr;
  llvm::AtomicRMWInst *AtomicRmw = nullptr;
  llvm::StoreInst *BeforePopNonRegStore = nullptr;
  llvm::StoreInst *CheckBlockNonRegStore = nullptr;
  llvm::LoadInst *ReadCanaryPopReg = nullptr;
  llvm::StoreInst *ReadSinkStore = nullptr;
  llvm::PHINode *CommonRetPhi = nullptr;
  llvm::CallInst *PseudoProbeBeforePop = nullptr;
  llvm::CallInst *PseudoProbeInCommonRet = nullptr;
  llvm::Instruction *AfterTailCallAdd = nullptr;
};

DummyCanaryPopFixture buildCanaryDummyPopFunction(
    llvm::Module &module, const CanaryDummyPopGlobals &globals,
    const DummyCanaryPopBuildOptions &options) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, options.Name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail", function);
  llvm::BasicBlock *commonRet =
      options.UseTailCall
          ? llvm::BasicBlock::Create(context, "common.ret", function)
          : nullptr;
  llvm::BasicBlock *altPredecessor =
      options.SecondPredecessor
          ? llvm::BasicBlock::Create(context, "alt", function)
          : nullptr;
  llvm::BasicBlock *altRet =
      options.UseTailCall && options.CommonRetExtraPredecessor
          ? llvm::BasicBlock::Create(context, "alt.ret", function)
          : nullptr;

  DummyCanaryPopFixture fixture;
  fixture.Function = function;
  fixture.Success = success;
  fixture.CommonRet = commonRet;

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *canarySlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8),
      "saved_canary_ptr");
  llvm::Value *escapedSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 4),
      "escaped_local_ptr");
  llvm::LoadInst *prologueBase =
      loadRegister(builder, globals.FsOffset, "FS_OFFSET", "fs_base_save");
  llvm::Value *prologuePointer = builder.CreateIntToPtr(
      builder.CreateAdd(prologueBase, llvm::ConstantInt::get(i64Type, 40),
                        "tls_canary_save_addr"),
      ptrType, "tls_canary_save_ptr");
  llvm::Value *prologueCanary =
      builder.CreateLoad(i64Type, prologuePointer, "tls_canary_save");
  fixture.PrologueSave = builder.CreateStore(prologueCanary, canarySlot);
  builder.CreateStore(llvm::ConstantInt::get(i32Type, 7), escapedSlot);
  builder.CreateCall(globals.EscapeCallee->getFunctionType(),
                     globals.EscapeCallee, {escapedSlot});
  if (altPredecessor != nullptr || altRet != nullptr) {
    auto *branchCond = new llvm::GlobalVariable(
        module, llvm::Type::getInt1Ty(context), false,
        llvm::GlobalValue::ExternalLinkage, nullptr,
        std::string(options.Name) + ".branch_cond");
    llvm::Value *condition =
        builder.CreateLoad(llvm::Type::getInt1Ty(context), branchCond,
                           "branch_cond");
    builder.CreateCondBr(condition, check,
                         altPredecessor != nullptr ? altPredecessor : altRet);
  } else {
    builder.CreateBr(check);
  }
  if (altPredecessor != nullptr) {
    builder.SetInsertPoint(altPredecessor);
    builder.CreateBr(success);
  }
  if (altRet != nullptr) {
    builder.SetInsertPoint(altRet);
    builder.CreateBr(commonRet);
  }

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, canarySlot, "saved_canary");
  if (options.NonRegStoreInCheckBlockAfterSavedLoad) {
    fixture.CheckBlockNonRegStore = builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 321), globals.OrdinarySink);
  }
  llvm::LoadInst *tlsBase =
      loadRegister(builder, globals.FsOffset, "FS_OFFSET", "fs_base");
  llvm::Value *tlsPointer = builder.CreateIntToPtr(
      builder.CreateAdd(tlsBase, llvm::ConstantInt::get(i64Type, 40),
                        "tls_canary_addr"),
      ptrType, "tls_canary_ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(i64Type, tlsPointer, "tls_canary");
  llvm::Value *savedCompare = savedLoad;
  if (options.MaskedSavedCompare) {
    savedCompare = builder.CreateAnd(
        savedLoad, llvm::ConstantInt::get(i64Type, 0xffffffffULL),
        "saved_canary_low32");
  }
  llvm::Value *same =
      builder.CreateICmpEQ(savedCompare, tlsCanary, "canary_same");
  builder.CreateCondBr(same, success, failBlock);

  builder.SetInsertPoint(success);
  if (options.AddPseudoprobe) {
    llvm::Function *probeDeclaration =
        llvm::Intrinsic::getOrInsertDeclaration(&module,
                                                llvm::Intrinsic::pseudoprobe);
    fixture.PseudoProbeBeforePop = builder.CreateCall(
        probeDeclaration,
        {llvm::ConstantInt::get(i64Type, 1),
         llvm::ConstantInt::get(i64Type, 2),
         llvm::ConstantInt::get(i32Type, 0),
         llvm::ConstantInt::get(i64Type, 3)});
  }
  if (options.PopRdxBeforeCanary) {
    llvm::Value *rdxPtr = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "pop_rdx_ptr");
    fixture.PopRdxLoad =
        builder.CreateLoad(i64Type, rdxPtr, "pop_rdx");
    fixture.PopRdxStore =
        storeRegister(builder, globals.Rdx, fixture.PopRdxLoad, "RDX");
  }
  if (options.NonRegStoreBeforeCanaryPop) {
    fixture.BeforePopNonRegStore = builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 123), globals.OrdinarySink);
  }
  llvm::Value *canaryPopPtr = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "pop_canary_ptr");
  fixture.SharedCanaryPopPtr = canaryPopPtr;
  fixture.CanaryPopLoad =
      builder.CreateLoad(i64Type, canaryPopPtr, "pop_canary");
  std::string canaryPopName = options.CanaryPopReg->getName().str();
  fixture.CanaryPopStore = storeRegister(
      builder, options.CanaryPopReg, fixture.CanaryPopLoad, canaryPopName);
  if (options.OverwriteCanaryPopRegAfterPop) {
    fixture.PopRegOverwriteStore = builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0), options.CanaryPopReg);
  }
  if (options.ReadCanaryPopRegAfterPop) {
    fixture.ReadCanaryPopReg = loadRegister(
        builder, options.CanaryPopReg, canaryPopName, "canary_pop_read");
    fixture.ReadSinkStore =
        builder.CreateStore(fixture.ReadCanaryPopReg, globals.ReadSink);
  }
  if (options.SharedGepWithExtraLoad) {
    fixture.ExtraSharedGepLoad = builder.CreateLoad(
        i32Type, canaryPopPtr, "shared_gep_extra_load");
    fixture.ExtraSharedGepStore = builder.CreateStore(
        fixture.ExtraSharedGepLoad, globals.OrdinarySink);
  }
  if (options.AppendPartialWriteToPopReg) {
    llvm::Function *partialWrite =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
        module, ptrType, i32Type, 64, 32);
    fixture.PartialWriteCall = builder.CreateCall(
        partialWrite,
        {options.CanaryPopReg, llvm::ConstantInt::get(i32Type, 0),
         llvm::ConstantInt::get(i64Type, 0)});
  }
  if (options.AppendAtomicRmwOnPopReg) {
    fixture.AtomicRmw = builder.CreateAtomicRMW(
        llvm::AtomicRMWInst::Add, options.CanaryPopReg,
        llvm::ConstantInt::get(i64Type, 0), llvm::Align(8),
        llvm::AtomicOrdering::Monotonic);
  }
  if (options.AddRspReclaim) {
    fixture.RspLoad =
        loadRegister(builder, globals.Rsp, "RSP", "rsp_reclaim_load");
    if (options.NestedNegativeRspReclaim) {
      llvm::Value *inner = builder.CreateAdd(
          fixture.RspLoad, llvm::ConstantInt::getSigned(i64Type, -32),
          "rsp_reclaim_inner");
      fixture.RspAdd = builder.CreateAdd(
          inner, llvm::ConstantInt::getSigned(i64Type, 8),
          "rsp_reclaim_outer");
    } else {
      fixture.RspAdd = builder.CreateAdd(
          fixture.RspLoad, llvm::ConstantInt::get(i64Type, 16),
          "rsp_reclaim_add");
    }
    fixture.RspStore =
        storeRegister(builder, globals.Rsp, fixture.RspAdd, "RSP");
  }
  if (options.PopRbxAfter) {
    llvm::Value *rbxPtr = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "pop_rbx_ptr");
    fixture.PopRbxLoad =
        builder.CreateLoad(i64Type, rbxPtr, "pop_rbx");
    fixture.PopRbxStore =
        storeRegister(builder, globals.Rbx, fixture.PopRbxLoad, "RBX");
  }
  if (options.UseTailCall) {
    if (options.TailCallTakesPopRegPointer) {
      fixture.TailCall = builder.CreateCall(
          globals.PopRegSinkCallee->getFunctionType(),
          globals.PopRegSinkCallee, {options.CanaryPopReg});
    } else {
      fixture.TailCall = builder.CreateCall(
          globals.VarArgCallee->getFunctionType(), globals.VarArgCallee, {});
    }
    fixture.TailCall->setTailCallKind(llvm::CallInst::TCK_Tail);
    if (options.OrdinaryInstAfterTailCall) {
      llvm::Value *addBase =
          fixture.RspAdd != nullptr
              ? fixture.RspAdd
              : (fixture.RspLoad != nullptr
                     ? static_cast<llvm::Value *>(fixture.RspLoad)
                     : static_cast<llvm::Value *>(fixture.PopRdxLoad));
      fixture.AfterTailCallAdd = llvm::cast<llvm::Instruction>(
          builder.CreateAdd(addBase, llvm::ConstantInt::get(i64Type, 1),
                            "after_tail_call_add"));
    }
    builder.CreateBr(commonRet);
    builder.SetInsertPoint(commonRet);
    if (options.CommonRetExtraPredecessor) {
      fixture.CommonRetPhi = builder.CreatePHI(i64Type, 2, "common.ret.phi");
      fixture.CommonRetPhi->addIncoming(llvm::ConstantInt::get(i64Type, 0),
                                        success);
      fixture.CommonRetPhi->addIncoming(llvm::ConstantInt::get(i64Type, 1),
                                        altRet);
    }
    if (options.AddPseudoprobe) {
      llvm::Function *probeDeclaration =
          llvm::Intrinsic::getOrInsertDeclaration(
              &module, llvm::Intrinsic::pseudoprobe);
      fixture.PseudoProbeInCommonRet = builder.CreateCall(
          probeDeclaration,
          {llvm::ConstantInt::get(i64Type, 4),
           llvm::ConstantInt::get(i64Type, 5),
           llvm::ConstantInt::get(i32Type, 0),
           llvm::ConstantInt::get(i64Type, 6)});
    }
    builder.CreateRetVoid();
  } else {
    builder.CreateRetVoid();
  }

  builder.SetInsertPoint(failBlock);
  builder.CreateCall(globals.StackChkFail->getFunctionType(),
                     globals.StackChkFail, {});
  builder.CreateUnreachable();
  return fixture;
}

// GCC -Os cold epilogue `pop` into a caller-saved scratch register that reads
// the just-validated canary slot before a vararg tail call.  Removing the
// dummy load/store must let the prologue canary save and FS_OFFSET load die
// while keeping the @RSP reclamation, callee-saved pop and tail call intact.
bool testCanaryEpilogueDummyPopBeforeTailCallRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-tailcall", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_before_tailcall";
  options.UseTailCall = true;
  options.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryPopLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryPopStoreHandle(fixture.CanaryPopStore);
  llvm::WeakTrackingVH popRdxLoadHandle(fixture.PopRdxLoad);
  llvm::WeakTrackingVH popRdxStoreHandle(fixture.PopRdxStore);
  llvm::WeakTrackingVH popRbxLoadHandle(fixture.PopRbxLoad);
  llvm::WeakTrackingVH popRbxStoreHandle(fixture.PopRbxStore);
  llvm::WeakTrackingVH rspLoadHandle(fixture.RspLoad);
  llvm::WeakTrackingVH rspAddHandle(fixture.RspAdd);
  llvm::WeakTrackingVH rspStoreHandle(fixture.RspStore);
  llvm::WeakTrackingVH tailCallHandle(fixture.TailCall);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  auto *rspAddInst =
      llvm::dyn_cast_or_null<llvm::BinaryOperator>(rspAddHandle);
  auto *rspAddConstant =
      rspAddInst != nullptr
          ? llvm::dyn_cast<llvm::ConstantInt>(rspAddInst->getOperand(1))
          : nullptr;
  auto *tailCall = llvm::dyn_cast_or_null<llvm::CallInst>(tailCallHandle);
  bool tailCallPreserved =
      tailCall != nullptr && tailCall->isTailCall() &&
      tailCall->getCalledFunction() != nullptr &&
      tailCall->getCalledFunction()->getName() == "vararg_callee";
  return expect(summary.CanaryChecksRemoved == 1,
                "dummy-pop tail-call canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 1,
                "dummy-pop tail-call removal was not counted in summary") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "dummy-pop tail-call kept the fail call") &&
         expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "dummy-pop tail-call kept an FS_OFFSET load") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                    prologueSaveHandle) == nullptr,
                "dummy-pop tail-call kept the prologue canary store") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(
                    canaryPopLoadHandle) == nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        canaryPopStoreHandle) == nullptr,
                "dummy-pop tail-call kept the canary slot pop") &&
         expect(!hasRegisterStore(*fixture.Function, "RCX"),
                "dummy-pop tail-call kept the dummy @RCX store") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(popRdxLoadHandle) !=
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(popRdxStoreHandle) !=
                        nullptr,
                "dummy-pop tail-call removed the @RDX pop") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(rspLoadHandle) !=
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(rspStoreHandle) !=
                        nullptr &&
                    rspAddConstant != nullptr &&
                    rspAddConstant->getSExtValue() == 16,
                "dummy-pop tail-call removed the @RSP += 16 reclamation") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(popRbxLoadHandle) !=
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(popRbxStoreHandle) !=
                        nullptr,
                "dummy-pop tail-call removed the pop @RBX") &&
         expect(tailCallPreserved,
                "dummy-pop tail-call removed the vararg tail call") &&
         expect(hasCallTo(*fixture.Function, "escape_callee"),
                "dummy-pop tail-call removed the escaped-frame call") &&
         verifyOk(module,
                  "module failed verifier after dummy-pop tail-call removal");
}

// Direct-return epilogue: popping the canary slot into a non-return register
// (RCX) is removable, while popping it into the ABI return register (RAX)
// without a full overwrite before `ret` must stay conservative.
bool testCanaryEpilogueDummyPopBeforeDirectRetRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-direct-ret", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);

  DummyCanaryPopBuildOptions rcxOptions;
  rcxOptions.Name = "dummy_pop_direct_ret_rcx";
  rcxOptions.UseTailCall = false;
  rcxOptions.PopRbxAfter = false;
  rcxOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture rcxFixture =
      buildCanaryDummyPopFunction(module, globals, rcxOptions);

  DummyCanaryPopBuildOptions raxOptions;
  raxOptions.Name = "dummy_pop_direct_ret_rax";
  raxOptions.UseTailCall = false;
  raxOptions.PopRbxAfter = false;
  raxOptions.CanaryPopReg = globals.Rax;
  DummyCanaryPopFixture raxFixture =
      buildCanaryDummyPopFunction(module, globals, raxOptions);

  llvm::WeakTrackingVH rcxPrologueHandle(rcxFixture.PrologueSave);
  llvm::WeakTrackingVH rcxCanaryLoadHandle(rcxFixture.CanaryPopLoad);
  llvm::WeakTrackingVH rcxCanaryStoreHandle(rcxFixture.CanaryPopStore);
  llvm::WeakTrackingVH rcxRspAddHandle(rcxFixture.RspAdd);
  llvm::WeakTrackingVH rcxRspStoreHandle(rcxFixture.RspStore);
  llvm::WeakTrackingVH rcxPopRdxStoreHandle(rcxFixture.PopRdxStore);
  llvm::WeakTrackingVH raxPrologueHandle(raxFixture.PrologueSave);
  llvm::WeakTrackingVH raxCanaryLoadHandle(raxFixture.CanaryPopLoad);
  llvm::WeakTrackingVH raxCanaryStoreHandle(raxFixture.CanaryPopStore);
  llvm::WeakTrackingVH raxRspStoreHandle(raxFixture.RspStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 2,
                "direct-ret dummy-pop canary checks were not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 1,
                "direct-ret dummy-pop summary count mismatch") &&
         expect(!hasCallTo(*rcxFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*raxFixture.Function, "__stack_chk_fail"),
                "direct-ret dummy-pop kept a fail call") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(rcxPrologueHandle) ==
                        nullptr,
                "direct-ret RCX dummy pop kept the prologue canary store") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(rcxCanaryLoadHandle) ==
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        rcxCanaryStoreHandle) == nullptr,
                "direct-ret RCX dummy pop was not removed") &&
         expect(!hasRegisterLoad(*rcxFixture.Function, "FS_OFFSET"),
                "direct-ret RCX dummy pop kept an FS_OFFSET load") &&
         expect(llvm::dyn_cast_or_null<llvm::BinaryOperator>(rcxRspAddHandle) !=
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        rcxRspStoreHandle) != nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        rcxPopRdxStoreHandle) != nullptr,
                "direct-ret RCX dummy pop removed kept epilogue ops") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(raxPrologueHandle) !=
                        nullptr,
                "direct-ret RAX dummy pop removed the prologue canary store") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(raxCanaryLoadHandle) !=
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        raxCanaryStoreHandle) != nullptr,
                "direct-ret RAX dummy pop was incorrectly removed") &&
         expect(hasRegisterLoad(*raxFixture.Function, "FS_OFFSET"),
                "direct-ret RAX dummy pop removed its prologue FS_OFFSET read") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(raxRspStoreHandle) !=
                    nullptr,
                "direct-ret RAX dummy pop removed the RSP reclaim") &&
         verifyOk(module,
                  "module failed verifier after direct-ret dummy-pop test");
}

// A second predecessor of the success block means the canary slot value is no
// longer guaranteed by the removed check, so the pop and prologue store stay.
bool testCanaryEpilogueDummyPopMultiPredecessorKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-multi-pred", context);
  attachTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_multi_predecessor";
  options.UseTailCall = true;
  options.SecondPredecessor = true;
  options.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryStoreHandle(fixture.CanaryPopStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "multi-predecessor canary check was not removed") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "multi-predecessor canary kept the fail call") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(canaryLoadHandle) !=
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(canaryStoreHandle) !=
                        nullptr,
                "multi-predecessor dummy pop was incorrectly removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(prologueSaveHandle) !=
                        nullptr,
                "multi-predecessor dummy pop removed the prologue canary "
                "store") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "multi-predecessor dummy pop removed the prologue FS_OFFSET "
                "read") &&
         verifyOk(module,
                  "module failed verifier after multi-predecessor canary test");
}

// Conservative rejection cases: a non-register store before the canary pop,
// a read of the popped scratch register before the tail call, and a pop into
// a callee-saved ABI Unaffected register must all keep the pop and prologue
// canary store.
bool testCanaryEpilogueDummyPopStoreBeforePopOrRegReadAfterKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-kept", context);
  attachTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);

  DummyCanaryPopBuildOptions storeOptions;
  storeOptions.Name = "dummy_pop_store_before";
  storeOptions.UseTailCall = true;
  storeOptions.NonRegStoreBeforeCanaryPop = true;
  storeOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture storeFixture =
      buildCanaryDummyPopFunction(module, globals, storeOptions);

  DummyCanaryPopBuildOptions readOptions;
  readOptions.Name = "dummy_pop_reg_read_after";
  readOptions.UseTailCall = true;
  readOptions.ReadCanaryPopRegAfterPop = true;
  readOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture readFixture =
      buildCanaryDummyPopFunction(module, globals, readOptions);

  DummyCanaryPopBuildOptions calleeSavedOptions;
  calleeSavedOptions.Name = "dummy_pop_callee_saved_rbx";
  calleeSavedOptions.UseTailCall = true;
  calleeSavedOptions.PopRbxAfter = false;
  calleeSavedOptions.CanaryPopReg = globals.Rbx;
  DummyCanaryPopFixture calleeSavedFixture =
      buildCanaryDummyPopFunction(module, globals, calleeSavedOptions);

  llvm::WeakTrackingVH storePrologueHandle(storeFixture.PrologueSave);
  llvm::WeakTrackingVH storeLoadHandle(storeFixture.CanaryPopLoad);
  llvm::WeakTrackingVH storeStoreHandle(storeFixture.CanaryPopStore);
  llvm::WeakTrackingVH beforeStoreHandle(
      storeFixture.BeforePopNonRegStore);
  llvm::WeakTrackingVH readPrologueHandle(readFixture.PrologueSave);
  llvm::WeakTrackingVH readLoadHandle(readFixture.CanaryPopLoad);
  llvm::WeakTrackingVH readStoreHandle(readFixture.CanaryPopStore);
  llvm::WeakTrackingVH readRegHandle(readFixture.ReadCanaryPopReg);
  llvm::WeakTrackingVH calleeSavedPrologueHandle(
      calleeSavedFixture.PrologueSave);
  llvm::WeakTrackingVH calleeSavedLoadHandle(
      calleeSavedFixture.CanaryPopLoad);
  llvm::WeakTrackingVH calleeSavedStoreHandle(
      calleeSavedFixture.CanaryPopStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  auto keptPop = [](llvm::WeakTrackingVH &loadHandle,
                    llvm::WeakTrackingVH &storeHandle,
                    llvm::WeakTrackingVH &prologueHandle) {
    return llvm::dyn_cast_or_null<llvm::LoadInst>(loadHandle) != nullptr &&
           llvm::dyn_cast_or_null<llvm::StoreInst>(storeHandle) != nullptr &&
           llvm::dyn_cast_or_null<llvm::StoreInst>(prologueHandle) != nullptr;
  };
  return expect(summary.CanaryChecksRemoved == 3,
                "conservative dummy-pop canary checks were not removed") &&
         expect(!hasCallTo(*storeFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*readFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*calleeSavedFixture.Function,
                               "__stack_chk_fail"),
                "conservative dummy-pop kept a fail call") &&
         expect(keptPop(storeLoadHandle, storeStoreHandle,
                        storePrologueHandle),
                "non-register store before dummy pop did not keep the pop") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(beforeStoreHandle) !=
                    nullptr,
                "non-register store before dummy pop was removed") &&
         expect(keptPop(readLoadHandle, readStoreHandle, readPrologueHandle),
                "register read after dummy pop did not keep the pop") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(readRegHandle) !=
                        nullptr &&
                    hasRegisterLoad(*readFixture.Function, "RCX"),
                "register read after dummy pop was removed") &&
         expect(keptPop(calleeSavedLoadHandle, calleeSavedStoreHandle,
                        calleeSavedPrologueHandle),
                "callee-saved dummy pop target did not keep the pop") &&
         expect(hasRegisterStore(*calleeSavedFixture.Function, "RBX"),
                "callee-saved dummy pop target store was removed") &&
         expect(hasRegisterLoad(*storeFixture.Function, "FS_OFFSET") &&
                    hasRegisterLoad(*readFixture.Function, "FS_OFFSET") &&
                    hasRegisterLoad(*calleeSavedFixture.Function, "FS_OFFSET"),
                "conservative dummy-pop removed a prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after conservative dummy-pop test");
}

bool canaryDummyPopKept(llvm::WeakTrackingVH &loadHandle,
                        llvm::WeakTrackingVH &storeHandle,
                        llvm::WeakTrackingVH &prologueHandle) {
  return llvm::dyn_cast_or_null<llvm::LoadInst>(loadHandle) != nullptr &&
         llvm::dyn_cast_or_null<llvm::StoreInst>(storeHandle) != nullptr &&
         llvm::dyn_cast_or_null<llvm::StoreInst>(prologueHandle) != nullptr;
}

// A tail-call epilogue that also shares its return block with a second
// predecessor (carrying a PHI) and carries `llvm.pseudoprobe` markers must
// still be recognized and cleaned.
bool testCanaryEpilogueDummyPopSharedRetPhiPseudoProbeRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-shared-ret-phi", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_shared_ret_phi_pseudoprobe";
  options.UseTailCall = true;
  options.CommonRetExtraPredecessor = true;
  options.AddPseudoprobe = true;
  options.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryPopLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryPopStoreHandle(fixture.CanaryPopStore);
  llvm::WeakTrackingVH tailCallHandle(fixture.TailCall);
  llvm::WeakTrackingVH rspStoreHandle(fixture.RspStore);
  llvm::WeakTrackingVH commonRetPhiHandle(fixture.CommonRetPhi);
  llvm::WeakTrackingVH probeBeforePopHandle(fixture.PseudoProbeBeforePop);
  llvm::WeakTrackingVH probeInCommonRetHandle(fixture.PseudoProbeInCommonRet);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  auto *tailCall = llvm::dyn_cast_or_null<llvm::CallInst>(tailCallHandle);
  bool tailCallPreserved =
      tailCall != nullptr && tailCall->isTailCall() &&
      tailCall->getCalledFunction() != nullptr &&
      tailCall->getCalledFunction()->getName() == "vararg_callee";
  return expect(summary.CanaryChecksRemoved == 1,
                "shared-ret PHI canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 1,
                "shared-ret PHI dummy pop was not counted") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "shared-ret PHI kept the fail call") &&
         expect(!hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "shared-ret PHI kept an FS_OFFSET load") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                    prologueSaveHandle) == nullptr,
                "shared-ret PHI kept the prologue canary store") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(
                    canaryPopLoadHandle) == nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        canaryPopStoreHandle) == nullptr,
                "shared-ret PHI kept the canary slot pop") &&
         expect(!hasRegisterStore(*fixture.Function, "RCX"),
                "shared-ret PHI kept the dummy @RCX store") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(rspStoreHandle) !=
                    nullptr,
                "shared-ret PHI removed the @RSP reclamation") &&
         expect(tailCallPreserved,
                "shared-ret PHI removed the vararg tail call") &&
         expect(llvm::dyn_cast_or_null<llvm::PHINode>(commonRetPhiHandle) !=
                    nullptr,
                "shared-ret PHI removed the shared return PHI") &&
         expect(llvm::dyn_cast_or_null<llvm::CallInst>(
                    probeBeforePopHandle) != nullptr &&
                    llvm::dyn_cast_or_null<llvm::CallInst>(
                        probeInCommonRetHandle) != nullptr,
                "shared-ret PHI removed a pseudoprobe marker") &&
         verifyOk(module,
                  "module failed verifier after shared-ret PHI pop test");
}

// A full-width overwrite of the dummy-pop destination (`pop %rax` followed by
// `store i64 0, ptr @RAX`) makes both the tail-call and direct-ret shapes safe
// to clean even though RAX is an ABI return/vararg register.
bool testCanaryEpilogueDummyPopOverwrittenRaxRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-overwritten-rax", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);

  DummyCanaryPopBuildOptions tailOptions;
  tailOptions.Name = "dummy_pop_rax_overwritten_tailcall";
  tailOptions.UseTailCall = true;
  tailOptions.CanaryPopReg = globals.Rax;
  tailOptions.OverwriteCanaryPopRegAfterPop = true;
  DummyCanaryPopFixture tailFixture =
      buildCanaryDummyPopFunction(module, globals, tailOptions);

  DummyCanaryPopBuildOptions retOptions;
  retOptions.Name = "dummy_pop_rax_overwritten_ret";
  retOptions.UseTailCall = false;
  retOptions.PopRbxAfter = false;
  retOptions.CanaryPopReg = globals.Rax;
  retOptions.OverwriteCanaryPopRegAfterPop = true;
  DummyCanaryPopFixture retFixture =
      buildCanaryDummyPopFunction(module, globals, retOptions);

  llvm::WeakTrackingVH tailPrologueHandle(tailFixture.PrologueSave);
  llvm::WeakTrackingVH tailLoadHandle(tailFixture.CanaryPopLoad);
  llvm::WeakTrackingVH tailStoreHandle(tailFixture.CanaryPopStore);
  llvm::WeakTrackingVH tailOverwriteHandle(
      tailFixture.PopRegOverwriteStore);
  llvm::WeakTrackingVH tailRspStoreHandle(tailFixture.RspStore);
  llvm::WeakTrackingVH retPrologueHandle(retFixture.PrologueSave);
  llvm::WeakTrackingVH retLoadHandle(retFixture.CanaryPopLoad);
  llvm::WeakTrackingVH retStoreHandle(retFixture.CanaryPopStore);
  llvm::WeakTrackingVH retOverwriteHandle(retFixture.PopRegOverwriteStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 2,
                "overwritten-RAX dummy-pop checks were not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 2,
                "overwritten-RAX dummy pops were not counted") &&
         expect(!hasCallTo(*tailFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*retFixture.Function, "__stack_chk_fail"),
                "overwritten-RAX dummy pop kept a fail call") &&
         expect(!hasRegisterLoad(*tailFixture.Function, "FS_OFFSET") &&
                    !hasRegisterLoad(*retFixture.Function, "FS_OFFSET"),
                "overwritten-RAX dummy pop kept an FS_OFFSET load") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                    tailPrologueHandle) == nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        retPrologueHandle) == nullptr,
                "overwritten-RAX dummy pop kept the prologue canary store") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(tailLoadHandle) ==
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(tailStoreHandle) ==
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::LoadInst>(retLoadHandle) ==
                        nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(retStoreHandle) ==
                        nullptr,
                "overwritten-RAX dummy pop was not removed") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                    tailOverwriteHandle) != nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        retOverwriteHandle) != nullptr,
                "overwritten-RAX dummy pop removed the overwriting store") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(tailRspStoreHandle) !=
                    nullptr,
                "overwritten-RAX tail-call dummy pop removed the RSP reclaim") &&
         verifyOk(module,
                  "module failed verifier after overwritten-RAX pop test");
}

// Positive stack-pointer reclamation must be a full-width @RSP load with a
// net-positive signed delta; no reclamation or a nested negative-net delta
// keeps the dummy pop and prologue canary store.
bool testCanaryEpilogueDummyPopReclamationShapeKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-reclaim-shape", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);

  DummyCanaryPopBuildOptions noReclaimOptions;
  noReclaimOptions.Name = "dummy_pop_no_rsp_reclaim";
  noReclaimOptions.UseTailCall = true;
  noReclaimOptions.PopRbxAfter = false;
  noReclaimOptions.AddRspReclaim = false;
  noReclaimOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture noReclaimFixture =
      buildCanaryDummyPopFunction(module, globals, noReclaimOptions);

  DummyCanaryPopBuildOptions nestedOptions;
  nestedOptions.Name = "dummy_pop_nested_negative_rsp";
  nestedOptions.UseTailCall = true;
  nestedOptions.PopRbxAfter = false;
  nestedOptions.NestedNegativeRspReclaim = true;
  nestedOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture nestedFixture =
      buildCanaryDummyPopFunction(module, globals, nestedOptions);

  llvm::WeakTrackingVH noReclaimPrologueHandle(
      noReclaimFixture.PrologueSave);
  llvm::WeakTrackingVH noReclaimLoadHandle(noReclaimFixture.CanaryPopLoad);
  llvm::WeakTrackingVH noReclaimStoreHandle(noReclaimFixture.CanaryPopStore);
  llvm::WeakTrackingVH nestedPrologueHandle(nestedFixture.PrologueSave);
  llvm::WeakTrackingVH nestedLoadHandle(nestedFixture.CanaryPopLoad);
  llvm::WeakTrackingVH nestedStoreHandle(nestedFixture.CanaryPopStore);
  llvm::WeakTrackingVH nestedRspStoreHandle(nestedFixture.RspStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 2,
                "reclamation-shape canary checks were not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "reclamation-shape dummy pops were incorrectly removed") &&
         expect(!hasCallTo(*noReclaimFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*nestedFixture.Function, "__stack_chk_fail"),
                "reclamation-shape kept a fail call") &&
         expect(canaryDummyPopKept(noReclaimLoadHandle, noReclaimStoreHandle,
                                   noReclaimPrologueHandle),
                "missing @RSP reclamation did not keep the dummy pop") &&
         expect(canaryDummyPopKept(nestedLoadHandle, nestedStoreHandle,
                                   nestedPrologueHandle),
                "nested negative @RSP delta did not keep the dummy pop") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                    nestedRspStoreHandle) != nullptr,
                "nested negative @RSP delta removed the RSP store") &&
         expect(hasRegisterLoad(*noReclaimFixture.Function, "FS_OFFSET") &&
                    hasRegisterLoad(*nestedFixture.Function, "FS_OFFSET"),
                "reclamation-shape removed a prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after reclamation-shape pop test");
}

// A non-register store in the check block after the saved-canary load could
// rewrite the canary slot before the pop, so the dummy pop must stay.
bool testCanaryEpilogueDummyPopCheckBlockStoreKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-check-store", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_check_block_store";
  options.UseTailCall = true;
  options.PopRbxAfter = false;
  options.NonRegStoreInCheckBlockAfterSavedLoad = true;
  options.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryPopLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryPopStoreHandle(fixture.CanaryPopStore);
  llvm::WeakTrackingVH checkBlockStoreHandle(fixture.CheckBlockNonRegStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "check-block-store canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "check-block-store dummy pop was incorrectly removed") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "check-block-store kept the fail call") &&
         expect(canaryDummyPopKept(canaryPopLoadHandle, canaryPopStoreHandle,
                                   prologueSaveHandle),
                "check-block store did not keep the dummy pop") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                    checkBlockStoreHandle) != nullptr,
                "check-block store was removed") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "check-block store removed the prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after check-block store pop test");
}

// Indirect observations of the dummy-pop destination register after the pop
// must keep the pop: partial_write, atomicrmw, and using the register as a
// tail-call argument all observe the canary value before it is overwritten.
bool testCanaryEpilogueDummyPopIndirectObservationKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-observation", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);

  DummyCanaryPopBuildOptions partialOptions;
  partialOptions.Name = "dummy_pop_partial_write";
  partialOptions.UseTailCall = true;
  partialOptions.PopRbxAfter = false;
  partialOptions.AppendPartialWriteToPopReg = true;
  partialOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture partialFixture =
      buildCanaryDummyPopFunction(module, globals, partialOptions);

  DummyCanaryPopBuildOptions atomicOptions;
  atomicOptions.Name = "dummy_pop_atomic_rmw";
  atomicOptions.UseTailCall = true;
  atomicOptions.PopRbxAfter = false;
  atomicOptions.AppendAtomicRmwOnPopReg = true;
  atomicOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture atomicFixture =
      buildCanaryDummyPopFunction(module, globals, atomicOptions);

  DummyCanaryPopBuildOptions tailPtrOptions;
  tailPtrOptions.Name = "dummy_pop_tailcall_ptr_arg";
  tailPtrOptions.UseTailCall = true;
  tailPtrOptions.PopRbxAfter = false;
  tailPtrOptions.TailCallTakesPopRegPointer = true;
  tailPtrOptions.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture tailPtrFixture =
      buildCanaryDummyPopFunction(module, globals, tailPtrOptions);

  llvm::WeakTrackingVH partialPrologueHandle(partialFixture.PrologueSave);
  llvm::WeakTrackingVH partialLoadHandle(partialFixture.CanaryPopLoad);
  llvm::WeakTrackingVH partialStoreHandle(partialFixture.CanaryPopStore);
  llvm::WeakTrackingVH partialWriteHandle(partialFixture.PartialWriteCall);
  llvm::WeakTrackingVH atomicPrologueHandle(atomicFixture.PrologueSave);
  llvm::WeakTrackingVH atomicLoadHandle(atomicFixture.CanaryPopLoad);
  llvm::WeakTrackingVH atomicStoreHandle(atomicFixture.CanaryPopStore);
  llvm::WeakTrackingVH atomicRmwHandle(atomicFixture.AtomicRmw);
  llvm::WeakTrackingVH tailPtrPrologueHandle(tailPtrFixture.PrologueSave);
  llvm::WeakTrackingVH tailPtrLoadHandle(tailPtrFixture.CanaryPopLoad);
  llvm::WeakTrackingVH tailPtrStoreHandle(tailPtrFixture.CanaryPopStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 3,
                "indirect-observation canary checks were not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "indirect-observation dummy pops were incorrectly removed") &&
         expect(!hasCallTo(*partialFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*atomicFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*tailPtrFixture.Function, "__stack_chk_fail"),
                "indirect-observation kept a fail call") &&
         expect(canaryDummyPopKept(partialLoadHandle, partialStoreHandle,
                                   partialPrologueHandle),
                "partial_write did not keep the dummy pop") &&
         expect(llvm::dyn_cast_or_null<llvm::CallInst>(partialWriteHandle) !=
                    nullptr,
                "partial_write was removed") &&
         expect(canaryDummyPopKept(atomicLoadHandle, atomicStoreHandle,
                                   atomicPrologueHandle),
                "atomicrmw did not keep the dummy pop") &&
         expect(llvm::dyn_cast_or_null<llvm::AtomicRMWInst>(atomicRmwHandle) !=
                    nullptr,
                "atomicrmw was removed") &&
         expect(canaryDummyPopKept(tailPtrLoadHandle, tailPtrStoreHandle,
                                   tailPtrPrologueHandle),
                "tail-call pointer operand did not keep the dummy pop") &&
         expect(hasCallTo(*tailPtrFixture.Function, "pop_reg_sink"),
                "tail-call pointer operand call was removed") &&
         expect(hasRegisterLoad(*partialFixture.Function, "FS_OFFSET") &&
                    hasRegisterLoad(*atomicFixture.Function, "FS_OFFSET") &&
                    hasRegisterLoad(*tailPtrFixture.Function, "FS_OFFSET"),
                "indirect-observation removed a prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after indirect-observation pop test");
}

// A pop into RAX before a vararg tail call has no overwrite: preserving the
// SysV vararg AL vector count requires keeping the dummy pop.
bool testCanaryEpilogueDummyPopRaxTailCallKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-rax-tailcall", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_rax_tailcall";
  options.UseTailCall = true;
  options.PopRbxAfter = false;
  options.CanaryPopReg = globals.Rax;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryPopLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryPopStoreHandle(fixture.CanaryPopStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "RAX tail-call canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "RAX tail-call dummy pop was incorrectly removed") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "RAX tail-call kept the fail call") &&
         expect(canaryDummyPopKept(canaryPopLoadHandle, canaryPopStoreHandle,
                                   prologueSaveHandle),
                "RAX vararg tail-call protection was bypassed") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "RAX tail-call removed the prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after RAX tail-call pop test");
}

// Subregister normalization against ABI Unaffected effects and fail-closed
// callee-saved protection must keep EBX (aliasing RBX) and R12 pops even when
// a trimmed test ABI omits R12 from its effect list.
bool testCanaryEpilogueDummyPopSubregisterCalleeSavedKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-subreg", context);
  attachTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  llvm::GlobalVariable *ebx = createRegisterGlobal(module, "EBX");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");

  DummyCanaryPopBuildOptions ebxOptions;
  ebxOptions.Name = "dummy_pop_ebx_subregister";
  ebxOptions.UseTailCall = true;
  ebxOptions.PopRbxAfter = false;
  ebxOptions.CanaryPopReg = ebx;
  DummyCanaryPopFixture ebxFixture =
      buildCanaryDummyPopFunction(module, globals, ebxOptions);

  DummyCanaryPopBuildOptions r12Options;
  r12Options.Name = "dummy_pop_r12_callee_saved";
  r12Options.UseTailCall = true;
  r12Options.PopRbxAfter = false;
  r12Options.CanaryPopReg = r12;
  DummyCanaryPopFixture r12Fixture =
      buildCanaryDummyPopFunction(module, globals, r12Options);

  llvm::WeakTrackingVH ebxPrologueHandle(ebxFixture.PrologueSave);
  llvm::WeakTrackingVH ebxLoadHandle(ebxFixture.CanaryPopLoad);
  llvm::WeakTrackingVH ebxStoreHandle(ebxFixture.CanaryPopStore);
  llvm::WeakTrackingVH r12PrologueHandle(r12Fixture.PrologueSave);
  llvm::WeakTrackingVH r12LoadHandle(r12Fixture.CanaryPopLoad);
  llvm::WeakTrackingVH r12StoreHandle(r12Fixture.CanaryPopStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 2,
                "subregister/callee-saved canary checks were not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "subregister/callee-saved dummy pops were removed") &&
         expect(!hasCallTo(*ebxFixture.Function, "__stack_chk_fail") &&
                    !hasCallTo(*r12Fixture.Function, "__stack_chk_fail"),
                "subregister/callee-saved kept a fail call") &&
         expect(canaryDummyPopKept(ebxLoadHandle, ebxStoreHandle,
                                   ebxPrologueHandle),
                "EBX subregister did not keep the dummy pop against RBX") &&
         expect(canaryDummyPopKept(r12LoadHandle, r12StoreHandle,
                                   r12PrologueHandle),
                "R12 callee-saved did not keep the dummy pop") &&
         expect(hasRegisterLoad(*ebxFixture.Function, "FS_OFFSET") &&
                    hasRegisterLoad(*r12Fixture.Function, "FS_OFFSET"),
                "subregister/callee-saved removed a prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after subregister/callee-saved test");
}

// Removing the dummy pop load must not delete a GEP pointer that is still
// shared with another load, and must leave that load/store intact.
bool testCanaryEpilogueDummyPopSharedGepKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-shared-gep", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_shared_gep";
  options.UseTailCall = true;
  options.SharedGepWithExtraLoad = true;
  options.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryPopLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryPopStoreHandle(fixture.CanaryPopStore);
  llvm::WeakTrackingVH sharedGepHandle(fixture.SharedCanaryPopPtr);
  llvm::WeakTrackingVH extraLoadHandle(fixture.ExtraSharedGepLoad);
  llvm::WeakTrackingVH extraStoreHandle(fixture.ExtraSharedGepStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "shared-GEP canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 1,
                "shared-GEP dummy pop was not counted") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "shared-GEP kept the fail call") &&
         expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                    prologueSaveHandle) != nullptr,
                "shared-GEP removed the prologue canary store while an "
                "overlapping load remains") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(
                    canaryPopLoadHandle) == nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(
                        canaryPopStoreHandle) == nullptr,
                "shared-GEP kept the dummy pop") &&
         expect(llvm::dyn_cast_or_null<llvm::GetElementPtrInst>(
                    sharedGepHandle) != nullptr,
                "shared-GEP deleted the still-used GEP pointer") &&
         expect(llvm::dyn_cast_or_null<llvm::LoadInst>(extraLoadHandle) !=
                    nullptr &&
                    llvm::dyn_cast_or_null<llvm::StoreInst>(extraStoreHandle) !=
                        nullptr,
                "shared-GEP deleted the other shared-pointer user") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "shared-GEP removed the prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after shared-GEP pop test");
}

// A low-32 masked canary comparison still removes the check, but the epilogue
// dummy-pop rewrite requires the saved load to be compared directly at full
// width, so it must conservatively keep the pop.
bool testCanaryEpilogueDummyPopMaskedCompareKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-masked-compare", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_masked_compare";
  options.UseTailCall = true;
  options.MaskedSavedCompare = true;
  options.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryPopLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryPopStoreHandle(fixture.CanaryPopStore);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "masked-compare canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "masked-compare dummy pop was incorrectly removed") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "masked-compare canary kept the fail call") &&
         expect(canaryDummyPopKept(canaryPopLoadHandle, canaryPopStoreHandle,
                                   prologueSaveHandle),
                "masked-compare canary removed the dummy pop") &&
         expect(hasRegisterLoad(*fixture.Function, "FS_OFFSET"),
                "masked-compare dummy pop removed the prologue FS_OFFSET read") &&
         verifyOk(module,
                  "module failed verifier after masked-compare pop test");
}

// The native frame alloca may be deleted together with the removed saved-load
// chain.  The epilogue cleanup must observe the null tracked frame handle and
// skip instead of dereferencing the freed alloca.
bool testCanaryEpilogueDummyPopRemovedFrameAllocaSafe() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-removed-frame-alloca",
                      context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage,
      "dummy_pop_removed_frame_alloca", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *success =
      llvm::BasicBlock::Create(context, "success", function);
  llvm::BasicBlock *fail =
      llvm::BasicBlock::Create(context, "fail", function);

  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  frame->setAlignment(llvm::Align(16));
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "saved_canary_ptr");
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::LoadInst *savedLoad =
      builder.CreateLoad(i64Type, slot, "saved_canary");
  llvm::LoadInst *tlsBase =
      loadRegister(builder, globals.FsOffset, "FS_OFFSET", "fs_base");
  llvm::Value *tlsPointer = builder.CreateIntToPtr(
      builder.CreateAdd(tlsBase, llvm::ConstantInt::get(i64Type, 40),
                        "tls_canary_addr"),
      ptrType, "tls_canary_ptr");
  llvm::LoadInst *tlsCanary =
      builder.CreateLoad(i64Type, tlsPointer, "tls_canary");
  llvm::Value *same =
      builder.CreateICmpEQ(savedLoad, tlsCanary, "canary_same");
  builder.CreateCondBr(same, success, fail);

  builder.SetInsertPoint(success);
  builder.CreateRetVoid();

  builder.SetInsertPoint(fail);
  builder.CreateCall(globals.StackChkFail->getFunctionType(),
                     globals.StackChkFail, {});
  builder.CreateUnreachable();

  llvm::WeakTrackingVH frameHandle(frame);
  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "removed-frame-alloca canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "removed-frame-alloca dummy pop was incorrectly removed") &&
         expect(llvm::dyn_cast_or_null<llvm::AllocaInst>(frameHandle) ==
                    nullptr,
                "saved-load-only frame alloca was not cleaned up") &&
         expect(!hasCallTo(*function, "__stack_chk_fail"),
                "removed-frame-alloca kept the fail call") &&
         verifyOk(module,
                  "module failed verifier after removed-frame-alloca test");
}

// An ordinary (non-debug/pseudo) instruction after the tail call blocks the
// dummy-pop rewrite because the tail call is no longer immediately followed by
// pure debug markers before the terminator.
bool testCanaryEpilogueDummyPopInstAfterTailCallKept() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-canary-dummy-pop-after-tailcall", context);
  attachFullSysVTestAbi(module);
  CanaryDummyPopGlobals globals = createCanaryDummyPopGlobals(module);
  DummyCanaryPopBuildOptions options;
  options.Name = "dummy_pop_inst_after_tailcall";
  options.UseTailCall = true;
  options.OrdinaryInstAfterTailCall = true;
  options.CanaryPopReg = globals.Rcx;
  DummyCanaryPopFixture fixture =
      buildCanaryDummyPopFunction(module, globals, options);

  llvm::WeakTrackingVH prologueSaveHandle(fixture.PrologueSave);
  llvm::WeakTrackingVH canaryPopLoadHandle(fixture.CanaryPopLoad);
  llvm::WeakTrackingVH canaryPopStoreHandle(fixture.CanaryPopStore);
  llvm::WeakTrackingVH afterTailCallAddHandle(fixture.AfterTailCallAdd);

  auto summary = notdec::bin2llvm::runNativeStackCanaryCleanup(module);
  return expect(summary.CanaryChecksRemoved == 1,
                "after-tailcall canary check was not removed") &&
         expect(summary.DummyCanaryPopsRemoved == 0,
                "after-tailcall dummy pop was incorrectly removed") &&
         expect(!hasCallTo(*fixture.Function, "__stack_chk_fail"),
                "after-tailcall canary kept the fail call") &&
         expect(canaryDummyPopKept(canaryPopLoadHandle, canaryPopStoreHandle,
                                   prologueSaveHandle),
                "after-tailcall instruction did not keep the dummy pop") &&
         expect(llvm::dyn_cast_or_null<llvm::Instruction>(
                    afterTailCallAddHandle) != nullptr,
                "after-tailcall instruction was removed") &&
         verifyOk(module,
                  "module failed verifier after after-tailcall pop test");
}

bool testNativeMetadataMatchesRegister() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  bool ok = true;
  auto makeMetadata = [&](std::initializer_list<llvm::StringRef> fields) {
    llvm::SmallVector<llvm::Metadata *, 4> operands;
    for (llvm::StringRef field : fields) {
      operands.push_back(llvm::MDString::get(context, field));
    }
    return llvm::MDNode::get(context, operands);
  };

  llvm::MDNode *named = makeMetadata({"base=RDI", "name=RAX"});
  ok &= expect(nativeMetadataMatchesRegister(named, "RAX"),
               "nativeMetadataMatchesRegister did not match name field");
  ok &= expect(nativeMetadataMatchesRegister(named, "RDI"),
               "nativeMetadataMatchesRegister did not match base field");
  ok &= expect(!nativeMetadataMatchesRegister(named, "RBX"),
               "nativeMetadataMatchesRegister matched a different register");

  llvm::MDNode *baseOnly = makeMetadata({"base=RSI"});
  ok &= expect(nativeMetadataMatchesRegister(baseOnly, "RSI"),
               "nativeMetadataMatchesRegister did not match base-only field");
  ok &= expect(!nativeMetadataMatchesRegister(baseOnly, "RAX"),
               "nativeMetadataMatchesRegister matched wrong base-only field");

  llvm::MDNode *nameOnly = makeMetadata({"name=RCX"});
  ok &= expect(nativeMetadataMatchesRegister(nameOnly, "RCX"),
               "nativeMetadataMatchesRegister did not match name-only field");
  ok &= expect(!nativeMetadataMatchesRegister(nameOnly, "RDI"),
               "nativeMetadataMatchesRegister matched wrong name-only field");

  llvm::MDNode *unrelated = makeMetadata({"space=register", "offset=0"});
  ok &= expect(!nativeMetadataMatchesRegister(unrelated, "RAX"),
               "nativeMetadataMatchesRegister matched metadata without "
               "name/base");
  ok &= expect(!nativeMetadataMatchesRegister(nullptr, "RAX"),
               "nativeMetadataMatchesRegister accepted null metadata");
  return ok;
}

bool testNativeDecomposeAffineInt() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  llvm::Module module("native-decompose-affine-int", context);
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i128Type = llvm::Type::getInt128Ty(context);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {i64Type, i64Type, i128Type}, false),
      llvm::GlobalValue::ExternalLinkage, "affine_probe", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *y = function->getArg(1);
  llvm::Value *wide = function->getArg(2);
  auto i64 = [&](int64_t value) {
    return llvm::ConstantInt::getSigned(i64Type, value);
  };
  bool ok = true;

  {
    auto [root, offset] = nativeDecomposeAffineInt(nullptr);
    ok &= expect(root == nullptr && offset == 0,
                 "nativeDecomposeAffineInt did not handle null safely");
  }

  llvm::Value *nested = builder.CreateAdd(x, i64(5), "nested.add");
  nested = builder.CreateSub(nested, i64(3), "nested.sub");
  nested = builder.CreateAdd(nested, i64(10), "nested.add2");
  {
    auto [root, offset] = nativeDecomposeAffineInt(nested);
    ok &= expect(root == x && offset == 12,
                 "nativeDecomposeAffineInt did not fold nested add/sub");
  }

  llvm::Value *leftAdd = builder.CreateAdd(i64(9), x, "left.add");
  {
    auto [root, offset] = nativeDecomposeAffineInt(leftAdd);
    ok &= expect(root == x && offset == 9,
                 "nativeDecomposeAffineInt did not fold left constant add");
  }

  llvm::Value *leftSub = builder.CreateSub(i64(9), x, "left.sub");
  {
    auto [root, offset] = nativeDecomposeAffineInt(leftSub);
    ok &= expect(root == leftSub && offset == 0,
                 "nativeDecomposeAffineInt folded left constant sub");
  }

  llvm::Value *mixed = builder.CreateAdd(x, y, "mixed.add");
  {
    auto [root, offset] = nativeDecomposeAffineInt(mixed);
    ok &= expect(root == mixed && offset == 0,
                 "nativeDecomposeAffineInt folded non-constant add");
  }

  llvm::Value *wideAdd = builder.CreateAdd(
      wide, llvm::ConstantInt::getSigned(i128Type, 5), "wide.add");
  {
    auto [root, offset] = nativeDecomposeAffineInt(wideAdd);
    ok &= expect(root == wideAdd && offset == 0,
                 "nativeDecomposeAffineInt folded >64-bit constant");
  }

  llvm::Value *chain = x;
  for (int i = 0; i < 5; ++i) {
    chain = builder.CreateAdd(chain, i64(1), "depth.add");
  }
  {
    auto [root, offset] = nativeDecomposeAffineInt(chain, 0);
    ok &= expect(root == chain && offset == 0,
                 "nativeDecomposeAffineInt maxDepth=0 folded a layer");
  }
  {
    auto [root, offset] = nativeDecomposeAffineInt(chain, 3);
    ok &= expect(root != nullptr && root != chain && offset == 3,
                 "nativeDecomposeAffineInt did not stop at maxDepth");
    auto [restRoot, restOffset] = nativeDecomposeAffineInt(root);
    ok &= expect(restRoot == x && restOffset == 2,
                 "nativeDecomposeAffineInt maxDepth truncation lost remaining "
                 "layers");
  }
  {
    auto [root, offset] = nativeDecomposeAffineInt(chain);
    ok &= expect(root == x && offset == 5,
                 "nativeDecomposeAffineInt did not fold full chain");
  }

  llvm::Value *maxInner = builder.CreateAdd(
      x, i64(std::numeric_limits<int64_t>::max()), "overflow.add.inner");
  llvm::Value *maxOuter = builder.CreateAdd(maxInner, i64(1), "overflow.add");
  {
    auto [root, offset] = nativeDecomposeAffineInt(maxOuter);
    ok &= expect(root == maxInner && offset == 1,
                 "nativeDecomposeAffineInt ignored positive add overflow");
  }

  llvm::Value *minInner = builder.CreateAdd(
      x, i64(std::numeric_limits<int64_t>::min()), "overflow.neg.inner");
  llvm::Value *minOuter =
      builder.CreateSub(minInner, i64(1), "overflow.neg.outer");
  {
    auto [root, offset] = nativeDecomposeAffineInt(minOuter);
    ok &= expect(root == minInner && offset == -1,
                 "nativeDecomposeAffineInt ignored negative add overflow");
  }

  llvm::Value *subMin = builder.CreateSub(
      x, i64(std::numeric_limits<int64_t>::min()), "overflow.sub.min");
  {
    auto [root, offset] = nativeDecomposeAffineInt(subMin);
    ok &= expect(root == subMin && offset == 0,
                 "nativeDecomposeAffineInt ignored sub overflow");
  }

  builder.CreateRetVoid();
  return ok;
}


llvm::CallInst *findDirectCallTo(llvm::Function &function,
                                 llvm::StringRef calleeName) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == calleeName) {
      return call;
    }
  }
  return nullptr;
}

const llvm::StoreInst *findStoreToGlobal(const llvm::Function &function,
                                         const llvm::GlobalVariable *global) {
  const llvm::StoreInst *result = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == global) {
      result = store;
    }
  }
  return result;
}

bool moduleHasCallsiteSpOffsetMetadata(const llvm::Module &module) {
  for (const llvm::Function &function : module) {
    for (const llvm::Instruction &inst : llvm::instructions(function)) {
      if (inst.getMetadata("notdec.callsite_sp_offset") != nullptr) {
        return true;
      }
    }
  }
  return false;
}

void attachX64CalleeSavedStackTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__stack_drap_callee_saved_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;
  for (llvm::StringRef name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }
  addStackInput(abi, "stack", 8, 8);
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
  for (llvm::StringRef name : {"RBX", "RBP", "R12", "R13", "R14", "R15"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name.str();
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// Major-1 回归：DRAP 对齐帧 caller 把 callee-saved（Unaffected）入口值 %R13
// 写入 aligned 帧作为内部 callee 的传出栈实参，且帧内没有任何 load 读该槽
// （触发 isProvenCalleeSavedFrameStore 路径）。Phase 2 的 initializeOutgoing
// StackArguments 必须精确观察该槽的到达 store，而不能把它当死序言保存跳过；
// 三阶段后 callee 恢复 stack+8.arg 并返回之，caller 接收 R13 形参并完整传入，
// 顶层调用者提供 R13 实参，结果写入 sink。
bool testDrapAlignedFrameCalleeSavedOutgoingArgObserved() {
  llvm::LLVMContext context;
  llvm::Module module("stack-drap-aligned-callee-saved-arg", context);
  module.setDataLayout("e-p:64:64");
  attachX64CalleeSavedStackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "drap_cs_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const uint64_t wanted = 0x123456789ABCDEF0ULL;

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_cs_callee", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *calleeRsp =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *argAddr = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.addr");
    llvm::Value *argPtr = builder.CreateIntToPtr(argAddr, ptrType);
    llvm::Value *incoming =
        builder.CreateLoad(i64Type, argPtr, "stack.arg.load");
    storeRegister(builder, rax, incoming, "RAX");
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_cs_caller", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *r13Entry =
        loadRegister(builder, r13, "R13", "r13.entry");
    llvm::LoadInst *rspEntry =
        loadRegister(builder, rsp, "RSP", "rsp.entry");
    llvm::Value *preAlign = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
    llvm::Value *aligned = builder.CreateAnd(
        preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
    llvm::Value *currentSp = builder.CreateAdd(
        aligned, llvm::ConstantInt::get(i64Type, -32, true), "rsp.current");
    storeRegister(builder, rsp, currentSp, "RSP");
    llvm::Value *outgoingPtr =
        builder.CreateIntToPtr(currentSp, ptrType, "outgoing.arg.ptr");
    builder.CreateStore(r13Entry, outgoingPtr);
    builder.CreateCall(callee);
    llvm::Value *result = loadRegister(builder, rax, "RAX", "callee.result");
    builder.CreateStore(result, sink);
    builder.CreateRetVoid();
  }

  // 顶层内部调用者用本地常量供给 caller 的 R13 入口，使 Unaffected 入口
  // 需求可通过调用点 call_in 闭合提升为真实形参。
  llvm::Function *top = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_cs_top", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", top);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, r13, llvm::ConstantInt::get(i64Type, wanted),
                  "R13");
    builder.CreateCall(caller);
    builder.CreateRetVoid();
  }

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool ok = expect(hasNamedAlloca(*caller, "notdec_stack.aligned"),
                   "DRAP callee-saved caller did not create aligned frame") &&
            expect(!hasNamedAlloca(*caller, "notdec_stack.native"),
                   "DRAP callee-saved caller unexpectedly created native frame");
  llvm::CallInst *call = findDirectCallTo(*caller, "drap_cs_callee");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> spInfo =
      call == nullptr ? std::nullopt
                      : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(call != nullptr,
               "DRAP callee-saved caller direct call was missing") &&
        expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "DRAP callee-saved callsite metadata was not aligned at 0");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);
  call = findDirectCallTo(*caller, "drap_cs_callee");
  spInfo = call == nullptr ? std::nullopt
                           : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "Phase 1 did not preserve aligned callsite metadata");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOpts;
  demandOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOpts);
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *r13Facts =
      nullptr;
  for (const auto &fact : demand.Functions) {
    if (fact.FunctionName != "drap_cs_caller") {
      continue;
    }
    auto it = fact.Registers.find("R13");
    if (it != fact.Registers.end()) {
      r13Facts = &it->second;
    }
  }
  ok &= expect(r13Facts != nullptr,
               "DRAP callee-saved caller R13 demand facts missing");
  if (r13Facts != nullptr) {
    ok &= expect(r13Facts->EntryObserved == llvm::APInt::getAllOnes(64),
                 "Phase 2 did not observe R13 stored as aligned stack arg");
    ok &= expect(r13Facts->EntryDemanded == llvm::APInt::getAllOnes(64),
                 "Phase 2 did not demand R13 as caller entry parameter");
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                            rewriteOpts);

  callee = module.getFunction("drap_cs_callee");
  caller = module.getFunction("drap_cs_caller");
  top = module.getFunction("drap_cs_top");
  ok &= expect(callee != nullptr && caller != nullptr && top != nullptr,
               "DRAP callee-saved test functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(64),
                 "DRAP callee-saved callee did not recover i64 stack arg");
    if (callee->arg_size() == 1) {
      ok &= expect(callee->getArg(0)->getName() == "stack+8.arg",
                   "DRAP callee-saved callee stack arg has wrong name");
      bool returnsArg = false;
      for (llvm::Instruction &inst : llvm::instructions(*callee)) {
        if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
          returnsArg |= ret->getReturnValue() == callee->getArg(0);
        }
      }
      ok &= expect(callee->getReturnType()->isIntegerTy(64) && returnsArg,
                   "DRAP callee-saved callee did not return stack arg");
    }
  }
  if (caller != nullptr) {
    ok &= expect(caller->arg_size() == 1 &&
                     caller->getArg(0)->getType()->isIntegerTy(64),
                 "DRAP callee-saved caller did not recover i64 R13 parameter");
    call = findDirectCallTo(*caller, "drap_cs_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     call->getType()->isIntegerTy(64),
                 "DRAP callee-saved caller did not pass/return i64 call");
    if (call != nullptr && call->arg_size() == 1 &&
        caller->arg_size() == 1) {
      ok &= expect(call->getArgOperand(0) == caller->getArg(0),
                   "DRAP caller did not pass its R13 argument to callee");
    }
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
    ok &= expect(sinkStore != nullptr && call != nullptr &&
                     sinkStore->getValueOperand() == call,
                 "DRAP caller callee return did not feed result sink");
    ok &= expect(!hasRegisterLoad(*caller, "R13") &&
                     !hasRegisterLoad(*caller, "RSP"),
                 "DRAP callee-saved caller kept raw R13/RSP reads");
  }
  if (top != nullptr) {
    llvm::CallInst *topCall = findDirectCallTo(*top, "drap_cs_caller");
    ok &= expect(topCall != nullptr && topCall->arg_size() == 1,
                 "DRAP top caller did not pass R13 argument");
    if (topCall != nullptr && topCall->arg_size() == 1) {
      auto *arg = llvm::dyn_cast<llvm::ConstantInt>(
          topCall->getArgOperand(0));
      ok &= expect(arg != nullptr && arg->getZExtValue() == wanted,
                   "DRAP top caller R13 argument value mismatch");
    }
  }
  ok &= expect(!moduleHasCallsiteSpOffsetMetadata(module),
               "DRAP callee-saved test retained callsite_sp_offset metadata");
  return ok && verifyOk(
                   module,
                   "module failed verifier after DRAP callee-saved stack test");
}

// Major-2 回归：DRAP 对齐帧 caller 先向 aligned 栈实参槽写入 callee-saved
// %R13，中间隔一个可分析内部调用（不触碰该槽），再调用读取
// [RSP.entry+8] 的目标内部 callee。Phase 2 的到达写收集必须穿过中间调用
// 继续向上观察 %R13；三阶段后 callee 收到真实 %R13 值（而非 0）。
bool testDrapAlignedFrameOutgoingArgObservedAcrossCall() {
  llvm::LLVMContext context;
  llvm::Module module("stack-drap-aligned-across-call", context);
  module.setDataLayout("e-p:64:64");
  attachX64CalleeSavedStackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "drap_bridge_sink");
  auto *middleSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "drap_bridge_middle_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const uint64_t wanted = 0x123456789ABCDEF0ULL;

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_bridge_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *calleeRsp =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *argAddr = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.addr");
    llvm::Value *argPtr = builder.CreateIntToPtr(argAddr, ptrType);
    llvm::Value *incoming =
        builder.CreateLoad(i64Type, argPtr, "stack.arg.load");
    storeRegister(builder, rax, incoming, "RAX");
    builder.CreateRetVoid();
  }

  llvm::Function *middle = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_bridge_middle",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", middle);
    llvm::IRBuilder<> builder(entry);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x77), middleSink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_bridge_caller",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *r13Entry =
        loadRegister(builder, r13, "R13", "r13.entry");
    llvm::LoadInst *rspEntry =
        loadRegister(builder, rsp, "RSP", "rsp.entry");
    llvm::Value *preAlign = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
    llvm::Value *aligned = builder.CreateAnd(
        preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
    llvm::Value *currentSp = builder.CreateAdd(
        aligned, llvm::ConstantInt::get(i64Type, -32, true), "rsp.current");
    storeRegister(builder, rsp, currentSp, "RSP");
    llvm::Value *outgoingPtr =
        builder.CreateIntToPtr(currentSp, ptrType, "outgoing.arg.ptr");
    builder.CreateStore(r13Entry, outgoingPtr);
    builder.CreateCall(middle);
    builder.CreateCall(callee);
    llvm::Value *result = loadRegister(builder, rax, "RAX", "callee.result");
    builder.CreateStore(result, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *top = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_bridge_top", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", top);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, r13, llvm::ConstantInt::get(i64Type, wanted),
                  "R13");
    builder.CreateCall(caller);
    builder.CreateRetVoid();
  }

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool ok = expect(hasNamedAlloca(*caller, "notdec_stack.aligned"),
                   "DRAP bridge caller did not create aligned frame") &&
            expect(!hasNamedAlloca(*caller, "notdec_stack.native"),
                   "DRAP bridge caller unexpectedly created native frame");
  llvm::CallInst *middleCall =
      findDirectCallTo(*caller, "drap_bridge_middle");
  llvm::CallInst *call = findDirectCallTo(*caller, "drap_bridge_callee");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> spInfo =
      call == nullptr ? std::nullopt
                      : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(middleCall != nullptr,
               "DRAP bridge caller intermediate call was missing") &&
        expect(call != nullptr,
               "DRAP bridge caller target call was missing") &&
        expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "DRAP bridge target callsite metadata was not aligned at 0");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);
  middleCall = findDirectCallTo(*caller, "drap_bridge_middle");
  call = findDirectCallTo(*caller, "drap_bridge_callee");
  spInfo = call == nullptr ? std::nullopt
                           : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(middleCall != nullptr,
               "DRAP bridge intermediate call disappeared before Phase 2") &&
        expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "Phase 1 did not preserve aligned bridge callsite metadata");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOpts;
  demandOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOpts);
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *r13Facts =
      nullptr;
  for (const auto &fact : demand.Functions) {
    if (fact.FunctionName != "drap_bridge_caller") {
      continue;
    }
    auto it = fact.Registers.find("R13");
    if (it != fact.Registers.end()) {
      r13Facts = &it->second;
    }
  }
  ok &= expect(r13Facts != nullptr,
               "DRAP bridge caller R13 demand facts missing");
  if (r13Facts != nullptr) {
    ok &= expect(r13Facts->EntryObserved == llvm::APInt::getAllOnes(64),
                 "Phase 2 did not observe R13 across intermediate call");
    ok &= expect(r13Facts->EntryDemanded == llvm::APInt::getAllOnes(64),
                 "Phase 2 did not demand R13 across intermediate call");
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                            rewriteOpts);

  callee = module.getFunction("drap_bridge_callee");
  caller = module.getFunction("drap_bridge_caller");
  top = module.getFunction("drap_bridge_top");
  ok &= expect(callee != nullptr && caller != nullptr && top != nullptr,
               "DRAP bridge test functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(64),
                 "DRAP bridge callee did not recover i64 stack arg");
    if (callee->arg_size() == 1) {
      ok &= expect(callee->getArg(0)->getName() == "stack+8.arg",
                   "DRAP bridge callee stack arg has wrong name");
      bool returnsArg = false;
      for (llvm::Instruction &inst : llvm::instructions(*callee)) {
        if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
          returnsArg |= ret->getReturnValue() == callee->getArg(0);
        }
      }
      ok &= expect(callee->getReturnType()->isIntegerTy(64) && returnsArg,
                   "DRAP bridge callee did not return stack arg");
    }
  }
  if (caller != nullptr) {
    ok &= expect(caller->arg_size() == 1 &&
                     caller->getArg(0)->getType()->isIntegerTy(64),
                 "DRAP bridge caller did not recover i64 R13 parameter");
    call = findDirectCallTo(*caller, "drap_bridge_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     call->getType()->isIntegerTy(64),
                 "DRAP bridge caller did not pass/return i64 call");
    if (call != nullptr && call->arg_size() == 1 &&
        caller->arg_size() == 1) {
      ok &= expect(call->getArgOperand(0) == caller->getArg(0),
                   "DRAP bridge caller did not pass real R13 to callee");
    }
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
    ok &= expect(sinkStore != nullptr && call != nullptr &&
                     sinkStore->getValueOperand() == call,
                 "DRAP bridge callee return did not feed result sink");
    ok &= expect(!hasRegisterLoad(*caller, "R13") &&
                     !hasRegisterLoad(*caller, "RSP"),
                 "DRAP bridge caller kept raw R13/RSP reads");
  }
  if (top != nullptr) {
    llvm::CallInst *topCall = findDirectCallTo(*top, "drap_bridge_caller");
    ok &= expect(topCall != nullptr && topCall->arg_size() == 1,
                 "DRAP bridge top caller did not pass R13 argument");
    if (topCall != nullptr && topCall->arg_size() == 1) {
      auto *arg =
          llvm::dyn_cast<llvm::ConstantInt>(topCall->getArgOperand(0));
      ok &= expect(arg != nullptr && arg->getZExtValue() == wanted,
                   "DRAP bridge top caller R13 argument value mismatch");
    }
  }
  ok &= expect(!moduleHasCallsiteSpOffsetMetadata(module),
               "DRAP bridge test retained callsite_sp_offset metadata");
  return ok && verifyOk(
                   module,
                   "module failed verifier after DRAP bridge stack test");
}

// Phase 1 证据对齐帧分支：DRAP caller 向 notdec_stack.aligned 写传出栈实参
// 后调用未知外部声明；通过公开 API runNativeLocalRegisterSSA 跑完整 Phase 1，
// !notdec.external_inputs 必须经 aligned callsite 元数据定位到 aligned
// alloca 上的 store，并把对齐帧栈实参记录进调用形状。
bool testDrapAlignedFramePhase1StackEvidenceCaptured() {
  llvm::LLVMContext context;
  llvm::Module module("stack-drap-evidence-aligned-stack-slot", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  for (const char *name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
    (void)createRegisterGlobal(module, name);
  }
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "drap_evidence_ext",
      module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_evidence_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *preAlign = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
  llvm::Value *aligned = builder.CreateAnd(
      preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
  llvm::Value *currentSp = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, -32, true), "rsp.current");
  storeRegister(builder, rsp, currentSp, "RSP");
  // 六个整型寄存器实参都写成本地定义，使 Phase 1 外部调用形状推断形成
  // 连续参数前缀并延伸到对齐帧上的第 7 个栈实参槽。
  unsigned registerArg = 1;
  for (const char *name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
    llvm::GlobalVariable *global = module.getGlobalVariable(name);
    storeRegister(builder, global,
                  llvm::ConstantInt::get(i64Type, registerArg++), name);
  }
  llvm::Value *argPtr =
      builder.CreateIntToPtr(currentSp, ptrType, "outgoing.arg.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x55AA55AAULL), argPtr);
  builder.CreateCall(external);
  builder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool ok = expect(hasNamedAlloca(*caller, "notdec_stack.aligned"),
                   "DRAP evidence caller did not create aligned frame");
  llvm::CallInst *rewrittenCall =
      findDirectCallTo(*caller, "drap_evidence_ext");
  ok &= expect(rewrittenCall != nullptr,
               "DRAP evidence caller external call missing");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> spInfo =
      rewrittenCall == nullptr
          ? std::nullopt
          : notdec::bin2llvm::readNativeCallsiteSpInfo(*rewrittenCall);
  ok &= expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "DRAP evidence callsite metadata was not aligned at 0");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);

  caller = module.getFunction("drap_evidence_caller");
  ok &= expect(caller != nullptr,
               "DRAP evidence caller disappeared after Phase 1");
  bool sawAlignedStackSlot = false;
  if (llvm::NamedMDNode *named =
          module.getNamedMetadata("notdec.external_inputs")) {
    for (llvm::MDNode *node : named->operands()) {
      bool calleeMatches = false;
      bool fixedMatches = false;
      bool stackSlotMatches = false;
      for (const llvm::MDOperand &operand : node->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
        if (text == nullptr) {
          continue;
        }
        llvm::StringRef value = text->getString();
        if (value == "callee=drap_evidence_ext") {
          calleeMatches = true;
        } else if (value == "fixed=7") {
          fixedMatches = true;
        } else if (value.starts_with("inputs=")) {
          llvm::SmallVector<llvm::StringRef, 16> entries;
          value.drop_front(llvm::StringRef("inputs=").size())
              .split(entries, ';');
          for (llvm::StringRef entry : entries) {
            llvm::SmallVector<llvm::StringRef, 10> fields;
            entry.split(fields, ',');
            if (fields.size() == 9 && fields[0] == "S" &&
                fields[2] == "stack" && fields[3] == "8" &&
                fields[4] == "8") {
              stackSlotMatches = true;
            }
          }
        }
      }
      if (calleeMatches && fixedMatches && stackSlotMatches) {
        sawAlignedStackSlot = true;
      }
    }
  }
  ok &= expect(sawAlignedStackSlot,
               "!notdec.external_inputs did not capture aligned frame stack "
               "argument");
  return ok && verifyOk(
                   module,
                   "module failed verifier after DRAP evidence stack test");
}

// 正例 1：DRAP AVX 对齐帧（and %RSP, -32）调用者向 aligned 帧写两个传出
// 栈实参（i32 + i64），内部 callee 读 [RSP_entry+8] / [RSP_entry+16]。
// stack-frame-rewrite 必须固化 aligned 调用点偏移，三阶段后 callee 恢复
// 两个栈形参且调用者正确传值、无 @RSP 读、metadata 收尾清除。
bool testDrapAlignedFrameOutgoingStackArgsEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("stack-drap-aligned-outgoing-args", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "drap_aligned_sink32");
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "drap_aligned_sink64");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const uint32_t wanted32 = 0x12345678U;
  const uint64_t wanted64 = 0x1122334455667788ULL;

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_aligned_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *calleeRsp =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *arg1Int = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg1.addr");
    llvm::Value *arg1Ptr = builder.CreateIntToPtr(arg1Int, ptrType);
    llvm::Value *arg1 =
        builder.CreateLoad(i32Type, arg1Ptr, "stack.arg1");
    builder.CreateStore(arg1, sink32);
    llvm::Value *arg2Int = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 16), "stack.arg2.addr");
    llvm::Value *arg2Ptr = builder.CreateIntToPtr(arg2Int, ptrType);
    llvm::Value *arg2 =
        builder.CreateLoad(i64Type, arg2Ptr, "stack.arg2");
    builder.CreateStore(arg2, sink64);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_aligned_caller",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *rspEntry =
        loadRegister(builder, rsp, "RSP", "rsp.entry");
    llvm::Value *preAlign = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
    llvm::Value *aligned = builder.CreateAnd(
        preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
    llvm::Value *currentSp = builder.CreateAdd(
        aligned, llvm::ConstantInt::get(i64Type, -64, true), "rsp.current");
    storeRegister(builder, rsp, currentSp, "RSP");
    llvm::Value *arg1Ptr =
        builder.CreateIntToPtr(currentSp, ptrType, "outgoing.arg1.ptr");
    builder.CreateStore(llvm::ConstantInt::get(i32Type, wanted32), arg1Ptr);
    llvm::Value *arg2Int = builder.CreateAdd(
        currentSp, llvm::ConstantInt::get(i64Type, 8), "outgoing.arg2.addr");
    llvm::Value *arg2Ptr =
        builder.CreateIntToPtr(arg2Int, ptrType, "outgoing.arg2.ptr");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, wanted64), arg2Ptr);
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  auto stackSummary =
      notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool ok = expect(hasNamedAlloca(*caller, "notdec_stack.aligned"),
                   "DRAP aligned frame alloca was not created") &&
            expect(!hasNamedAlloca(*caller, "notdec_stack.native"),
                   "DRAP caller unexpectedly created a native frame");
  llvm::CallInst *call = findDirectCallTo(*caller, "drap_aligned_callee");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> spInfo =
      call == nullptr ? std::nullopt
                      : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(call != nullptr,
               "DRAP aligned caller direct call was missing") &&
        expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "DRAP aligned callsite metadata was not attached at offset 0");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);
  call = findDirectCallTo(*caller, "drap_aligned_callee");
  spInfo = call == nullptr ? std::nullopt
                           : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "Phase 1 did not preserve aligned callsite metadata");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                            rewriteOpts);

  callee = module.getFunction("drap_aligned_callee");
  caller = module.getFunction("drap_aligned_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "DRAP aligned test functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 2,
                 "DRAP callee did not recover both stack parameters");
    if (callee->arg_size() == 2) {
      ok &= expect(callee->getArg(0)->getType()->isIntegerTy(32) &&
                       callee->getArg(1)->getType()->isIntegerTy(64),
                   "DRAP callee stack parameter types mismatch");
      const llvm::StoreInst *store32 = findStoreToGlobal(*callee, sink32);
      const llvm::StoreInst *store64 = findStoreToGlobal(*callee, sink64);
      ok &= expect(store32 != nullptr &&
                       store32->getValueOperand() == callee->getArg(0),
                   "DRAP callee i32 stack arg did not feed sink32");
      ok &= expect(store64 != nullptr &&
                       store64->getValueOperand() == callee->getArg(1),
                   "DRAP callee i64 stack arg did not feed sink64");
    }
    ok &= expect(!functionReadsRegisterGlobal(*callee, rsp),
                 "DRAP callee kept a @RSP read");
    ok &= expect(!hasRegisterLoad(*callee, "RSP"),
                 "DRAP callee kept a RSP register load");
  }
  if (caller != nullptr) {
    call = findDirectCallTo(*caller, "drap_aligned_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "DRAP caller did not pass both stack arguments");
    if (call != nullptr && call->arg_size() == 2) {
      auto *arg1 =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      auto *arg2 =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
      ok &= expect(arg1 != nullptr && arg1->getZExtValue() == wanted32,
                   "DRAP caller i32 stack argument value mismatch");
      ok &= expect(arg2 != nullptr && arg2->getZExtValue() == wanted64,
                   "DRAP caller i64 stack argument value mismatch");
    }
  }
  ok &= expect(!moduleHasCallsiteSpOffsetMetadata(module),
               "DRAP aligned test retained callsite_sp_offset metadata");
  return ok && verifyOk(
                   module,
                   "module failed verifier after DRAP aligned stack test");
}

// 正例 2：双帧共存隔离。caller 同时有 notdec_stack.native 与
// notdec_stack.aligned，并在两帧相同偏移处写入不同常量；对齐帧内调用的
// 栈实参只能取自 aligned 帧，不能跨帧串到 native 帧的值。
bool testDualNativeAndAlignedFrameCallsiteIsolation() {
  llvm::LLVMContext context;
  llvm::Module module("stack-dual-frame-isolation", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink0 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dual_frame_sink0");
  auto *sink1 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dual_frame_sink1");
  auto *nativeSink0 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dual_frame_native_sink0");
  auto *nativeSink1 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dual_frame_native_sink1");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const uint64_t native0 = 0x1111111111111111ULL;
  const uint64_t native1 = 0x2222222222222222ULL;
  const uint64_t aligned0 = 0x3333333333333333ULL;
  const uint64_t aligned1 = 0x4444444444444444ULL;

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dual_frame_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *calleeRsp =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *arg0Int = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 8), "dual.arg0.addr");
    llvm::Value *arg0Ptr = builder.CreateIntToPtr(arg0Int, ptrType);
    llvm::Value *arg0 =
        builder.CreateLoad(i64Type, arg0Ptr, "dual.arg0");
    builder.CreateStore(arg0, sink0);
    llvm::Value *arg1Int = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 16), "dual.arg1.addr");
    llvm::Value *arg1Ptr = builder.CreateIntToPtr(arg1Int, ptrType);
    llvm::Value *arg1 =
        builder.CreateLoad(i64Type, arg1Ptr, "dual.arg1");
    builder.CreateStore(arg1, sink1);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dual_frame_caller",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *rspEntry =
        loadRegister(builder, rsp, "RSP", "rsp.entry");
    // 先写对齐帧的传出栈实参，再写 native 帧同偏移的干扰值，使干扰 store
    // 更靠近 call：反向扫描必须依靠 address->Base == expectedFrame 过滤
    // 才能读到 aligned 帧的正确值。
    llvm::Value *preAlign = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, -64, true),
        "rsp.prealign");
    llvm::Value *aligned = builder.CreateAnd(
        preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
    llvm::Value *currentSp = builder.CreateAdd(
        aligned, llvm::ConstantInt::get(i64Type, -32, true), "rsp.current");
    storeRegister(builder, rsp, currentSp, "RSP");
    // DRAP aligned frame slots [alignedSP-32, alignedSP-24): frame offsets
    // 0 and 8.
    llvm::Value *aligned0Ptr =
        builder.CreateIntToPtr(currentSp, ptrType, "aligned0.ptr");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, aligned0),
                        aligned0Ptr);
    llvm::Value *aligned1Int = builder.CreateAdd(
        currentSp, llvm::ConstantInt::get(i64Type, 8), "aligned1.addr");
    llvm::Value *aligned1Ptr =
        builder.CreateIntToPtr(aligned1Int, ptrType, "aligned1.ptr");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, aligned1),
                        aligned1Ptr);
    // Native frame slots [entry-32, entry-24): frame offsets 0 and 8.
    llvm::Value *native0Int = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, -32, true),
        "native0.addr");
    llvm::Value *native0Ptr = builder.CreateIntToPtr(native0Int, ptrType);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, native0), native0Ptr);
    llvm::Value *native0Load =
        builder.CreateLoad(i64Type, native0Ptr, "native0.load");
    builder.CreateStore(native0Load, nativeSink0);
    llvm::Value *native1Int = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, -24, true),
        "native1.addr");
    llvm::Value *native1Ptr = builder.CreateIntToPtr(native1Int, ptrType);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, native1), native1Ptr);
    llvm::Value *native1Load =
        builder.CreateLoad(i64Type, native1Ptr, "native1.load");
    builder.CreateStore(native1Load, nativeSink1);
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  auto stackSummary =
      notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool ok = expect(hasNamedAlloca(*caller, "notdec_stack.native"),
                   "dual frame caller did not create notdec_stack.native") &&
            expect(hasNamedAlloca(*caller, "notdec_stack.aligned"),
                   "dual frame caller did not create notdec_stack.aligned");
  llvm::CallInst *call = findDirectCallTo(*caller, "dual_frame_callee");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> spInfo =
      call == nullptr ? std::nullopt
                      : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "dual frame callsite did not record an aligned offset 0");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                            rewriteOpts);

  callee = module.getFunction("dual_frame_callee");
  caller = module.getFunction("dual_frame_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "dual frame test functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 2,
                 "dual frame callee did not recover both stack parameters");
    const llvm::StoreInst *store0 = findStoreToGlobal(*callee, sink0);
    const llvm::StoreInst *store1 = findStoreToGlobal(*callee, sink1);
    ok &= expect(store0 != nullptr && callee->arg_size() == 2 &&
                     store0->getValueOperand() == callee->getArg(0) &&
                     store1 != nullptr &&
                     store1->getValueOperand() == callee->getArg(1),
                 "dual frame callee stack args did not feed both sinks");
  }
  if (caller != nullptr) {
    call = findDirectCallTo(*caller, "dual_frame_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "dual frame caller did not pass both stack arguments");
    if (call != nullptr && call->arg_size() == 2) {
      auto *arg0 =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      auto *arg1 =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
      ok &= expect(arg0 != nullptr && arg0->getZExtValue() == aligned0,
                   "dual frame caller mixed native value into aligned arg0");
      ok &= expect(arg1 != nullptr && arg1->getZExtValue() == aligned1,
                   "dual frame caller mixed native value into aligned arg1");
    }
  }
  ok &= expect(!moduleHasCallsiteSpOffsetMetadata(module),
               "dual frame test retained callsite_sp_offset metadata");
  return ok && verifyOk(module,
                        "module failed verifier after dual frame test");
}

// 负例 3：对齐帧尾调用绝不挂 "aligned" callsite_sp_offset；手工构造的
// 对齐帧尾调用在 resolveNativeCallerFrameStackSlot 中也保守返回 nullopt。
bool testAlignedFrameTailCallHasNoCallsiteSpMetadata() {
  llvm::LLVMContext context;
  llvm::Module module("stack-aligned-tail-call", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "aligned_tail_target",
      module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "aligned_tail_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *rspEntry =
      loadRegister(builder, rsp, "RSP", "rsp.entry");
  llvm::Value *preAlign = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
  llvm::Value *aligned = builder.CreateAnd(
      preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
  llvm::Value *currentSp = builder.CreateAdd(
      aligned, llvm::ConstantInt::get(i64Type, -32, true), "rsp.current");
  storeRegister(builder, rsp, currentSp, "RSP");
  llvm::Value *argPtr =
      builder.CreateIntToPtr(currentSp, ptrType, "tail.arg.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), argPtr);
  llvm::CallInst *tailCall = builder.CreateCall(voidType, callee);
  tailCall->setTailCall(true);
  builder.CreateRetVoid();

  auto stackSummary = notdec::bin2llvm::runNativeStackFrameRewrite(module);
  (void)stackSummary;
  bool ok = expect(hasNamedAlloca(*caller, "notdec_stack.aligned"),
                   "aligned tail call caller did not localize aligned frame") &&
            expect(tailCall->getMetadata("notdec.callsite_sp_offset") ==
                       nullptr,
                   "aligned frame tail call wrongly got callsite_sp_offset");
  // Manually attach aligned metadata to the tail call: resolution must stay
  // conservative because an aligned frame has no static EntrySP base.
  llvm::Metadata *fields[] = {
      llvm::ConstantAsMetadata::get(
          llvm::ConstantInt::get(i64Type, 0)),
      llvm::MDString::get(context, "aligned")};
  tailCall->setMetadata("notdec.callsite_sp_offset",
                        llvm::MDNode::get(context, fields));
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> resolved =
      notdec::bin2llvm::resolveNativeCallerFrameStackSlot(
          *tailCall, 8, 8, /*hasDynamicCallsiteSp=*/false,
          /*analysis=*/nullptr);
  ok &= expect(!resolved,
               "aligned frame tail call resolved to a stack slot");
  return ok && verifyOk(
                   module,
                   "module failed verifier after aligned tail call test");
}

// 负例 4：旧 readNativeCallsiteSpOffset 与对齐 metadata 隔离：带 "aligned"
// 的调用点由 readNativeCallsiteSpInfo 解析为 {offset,true}，旧接口必须返回
// nullopt；非对齐调用点仍按原格式兼容，畸形 metadata 一律拒绝。
bool testReadNativeCallsiteSpOffsetAlignedIsolation() {
  llvm::LLVMContext context;
  llvm::Module module("frame-utils-aligned-callsite-metadata", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "metadata_target",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "metadata_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  auto attach = [&](llvm::CallBase &call, llvm::ArrayRef<llvm::Metadata *> ops) {
    call.setMetadata("notdec.callsite_sp_offset",
                     llvm::MDNode::get(context, ops));
  };
  llvm::CallInst *alignedCall = builder.CreateCall(voidType, callee);
  {
    llvm::Metadata *ops[] = {
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i64Type, 24)),
        llvm::MDString::get(context, "aligned")};
    attach(*alignedCall, ops);
  }
  llvm::CallInst *normalCall = builder.CreateCall(voidType, callee);
  {
    llvm::Metadata *ops[] = {llvm::ConstantAsMetadata::get(
        llvm::ConstantInt::get(i64Type, 16))};
    attach(*normalCall, ops);
  }
  llvm::CallInst *wrongTagCall = builder.CreateCall(voidType, callee);
  {
    llvm::Metadata *ops[] = {
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i64Type, 8)),
        llvm::MDString::get(context, "native")};
    attach(*wrongTagCall, ops);
  }
  llvm::CallInst *threeOperandCall = builder.CreateCall(voidType, callee);
  {
    llvm::Metadata *ops[] = {
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i64Type, 8)),
        llvm::MDString::get(context, "aligned"),
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i64Type, 0))};
    attach(*threeOperandCall, ops);
  }
  llvm::CallInst *overflowCall = builder.CreateCall(voidType, callee);
  {
    llvm::Metadata *ops[] = {
        llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
            i64Type, std::numeric_limits<int64_t>::max())),
        llvm::MDString::get(context, "aligned")};
    attach(*overflowCall, ops);
  }
  builder.CreateRetVoid();

  bool ok = true;
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> alignedInfo =
      notdec::bin2llvm::readNativeCallsiteSpInfo(*alignedCall);
  ok &= expect(alignedInfo && alignedInfo->Aligned &&
                   alignedInfo->Offset == 24,
               "aligned callsite metadata was not decoded as {24, true}");
  ok &= expect(!notdec::bin2llvm::readNativeCallsiteSpOffset(*alignedCall),
               "legacy readNativeCallsiteSpOffset accepted aligned metadata");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> normalInfo =
      notdec::bin2llvm::readNativeCallsiteSpInfo(*normalCall);
  ok &= expect(normalInfo && !normalInfo->Aligned &&
                   normalInfo->Offset == 16,
               "legacy callsite metadata was not decoded as {16, false}");
  ok &= expect(notdec::bin2llvm::readNativeCallsiteSpOffset(*normalCall) ==
                   std::optional<int64_t>(16),
               "legacy readNativeCallsiteSpOffset rejected normal metadata");
  ok &= expect(!notdec::bin2llvm::readNativeCallsiteSpInfo(*wrongTagCall),
               "callsite metadata with unknown tag was accepted");
  ok &= expect(!notdec::bin2llvm::readNativeCallsiteSpOffset(*wrongTagCall),
               "legacy reader accepted callsite metadata with unknown tag");
  ok &= expect(!notdec::bin2llvm::readNativeCallsiteSpInfo(*threeOperandCall),
               "three-operand callsite metadata was accepted");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> resolvedAligned =
      notdec::bin2llvm::resolveNativeCallerFrameStackSlot(
          *alignedCall, 16, 8, /*hasDynamicCallsiteSp=*/false,
          /*analysis=*/nullptr);
  ok &= expect(resolvedAligned && resolvedAligned->Aligned &&
                   resolvedAligned->Offset == 32,
               "non-tail aligned callsite mapping did not add delta");
  ok &= expect(!notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
                   *alignedCall, 16, 8, /*hasDynamicCallsiteSp=*/false,
                   /*analysis=*/nullptr),
               "legacy resolver returned an aligned frame offset");
  ok &= expect(!notdec::bin2llvm::resolveNativeCallerFrameStackSlot(
                   *overflowCall, 16, 8, /*hasDynamicCallsiteSp=*/false,
                   /*analysis=*/nullptr),
               "aligned callsite offset overflow was accepted");
  return ok &&
         verifyOk(module,
                  "module failed verifier after aligned metadata test");
}


// 正例 1b：对齐帧栈实参由两条前驱分支写入不同值（多写/多前驱场景），
// 单支配 store 查找失败后必须经 canLoadStackSlotFromFrameBefore 从 aligned
// 帧安全回退成帧 load，callee 栈形参不被裁掉且不跨到 native 帧。
bool testDrapAlignedFrameMultiWriteStackArgLoadsThroughFrame() {
  llvm::LLVMContext context;
  llvm::Module module("stack-drap-aligned-multi-write", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "drap_multi_write_sink");
  auto *condGlobal = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "drap_multi_write_cond");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_multi_write_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *calleeRsp =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *argInt = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.addr");
    llvm::Value *argPtr = builder.CreateIntToPtr(argInt, ptrType);
    llvm::Value *arg = builder.CreateLoad(i64Type, argPtr, "stack.arg");
    builder.CreateStore(arg, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "drap_multi_write_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", caller);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", caller);
  llvm::BasicBlock *join =
      llvm::BasicBlock::Create(context, "join", caller);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *rspEntry =
        loadRegister(builder, rsp, "RSP", "rsp.entry");
    llvm::Value *preAlign = builder.CreateAdd(
        rspEntry, llvm::ConstantInt::get(i64Type, -16, true), "rsp.prealign");
    llvm::Value *aligned = builder.CreateAnd(
        preAlign, llvm::ConstantInt::get(i64Type, -32, true), "rsp.aligned");
    llvm::Value *currentSp = builder.CreateAdd(
        aligned, llvm::ConstantInt::get(i64Type, -32, true), "rsp.current");
    storeRegister(builder, rsp, currentSp, "RSP");
    llvm::Value *cond = builder.CreateLoad(
        llvm::Type::getInt1Ty(context), condGlobal, "branch.cond");
    builder.CreateCondBr(cond, left, right);
    builder.SetInsertPoint(left);
    llvm::Value *leftPtr =
        builder.CreateIntToPtr(currentSp, ptrType, "left.arg.ptr");
    builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0xAAAAAAAAAAAAAAAAULL), leftPtr);
    builder.CreateBr(join);
    builder.SetInsertPoint(right);
    llvm::Value *rightPtr =
        builder.CreateIntToPtr(currentSp, ptrType, "right.arg.ptr");
    builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0xBBBBBBBBBBBBBBBBULL), rightPtr);
    builder.CreateBr(join);
    builder.SetInsertPoint(join);
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  auto stackSummary =
      notdec::bin2llvm::runNativeStackFrameRewrite(module);
  bool ok = expect(hasNamedAlloca(*caller, "notdec_stack.aligned"),
                   "multi-write aligned caller did not create aligned frame");
  llvm::CallInst *call =
      findDirectCallTo(*caller, "drap_multi_write_callee");
  std::optional<notdec::bin2llvm::NativeCallsiteSpInfo> spInfo =
      call == nullptr ? std::nullopt
                      : notdec::bin2llvm::readNativeCallsiteSpInfo(*call);
  ok &= expect(spInfo && spInfo->Aligned && spInfo->Offset == 0,
               "multi-write aligned callsite metadata missing");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOpts;
  localOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOpts);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOpts;
  rewriteOpts.IgnoredRegisters = stackSummary.IgnoredRegisters;
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                            rewriteOpts);

  callee = module.getFunction("drap_multi_write_callee");
  caller = module.getFunction("drap_multi_write_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "multi-write aligned functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(64),
                 "multi-write aligned callee lost its stack parameter");
    const llvm::StoreInst *store = findStoreToGlobal(*callee, sink);
    ok &= expect(store != nullptr && callee->arg_size() == 1 &&
                     store->getValueOperand() == callee->getArg(0),
                 "multi-write aligned callee arg did not feed sink");
    ok &= expect(!functionReadsRegisterGlobal(*callee, rsp),
                 "multi-write aligned callee kept a @RSP read");
  }
  if (caller != nullptr) {
    call = findDirectCallTo(*caller, "drap_multi_write_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "multi-write aligned caller did not pass stack argument");
    if (call != nullptr && call->arg_size() == 1) {
      llvm::Value *arg = call->getArgOperand(0);
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> resolved;
      if (auto *argLoad = llvm::dyn_cast<llvm::LoadInst>(arg)) {
        resolved = notdec::bin2llvm::resolveNativeFrameConstantOffset(
            argLoad->getPointerOperand(), module.getDataLayout(),
            /*includeAligned=*/true, /*includeShadow=*/false);
      }
      auto containsConstant = [](auto &&self, const llvm::Value *value,
                                 uint64_t wanted, unsigned depth) -> bool {
        if (value == nullptr || depth > 8) {
          return false;
        }
        if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
          return constant->getZExtValue() == wanted;
        }
        if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
          return self(self, select->getTrueValue(), wanted, depth + 1) ||
                 self(self, select->getFalseValue(), wanted, depth + 1);
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
          for (llvm::Value *incoming : phi->incoming_values()) {
            if (self(self, incoming, wanted, depth + 1)) {
              return true;
            }
          }
          return false;
        }
        if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
          return self(self, cast->getOperand(0), wanted, depth + 1);
        }
        return false;
      };
      const bool loadedFromAlignedFrame =
          resolved && resolved->first != nullptr &&
          resolved->first->getName().starts_with("notdec_stack.aligned") &&
          resolved->second == 0;
      const bool carriesBothBranchValues =
          containsConstant(containsConstant, arg, 0xAAAAAAAAAAAAAAAAULL, 0) &&
          containsConstant(containsConstant, arg, 0xBBBBBBBBBBBBBBBBULL, 0);
      ok &= expect(loadedFromAlignedFrame || carriesBothBranchValues,
                   "multi-write aligned arg did not preserve both branch "
                   "values from the aligned frame");
    }
  }
  ok &= expect(!moduleHasCallsiteSpOffsetMetadata(module),
               "multi-write aligned test retained callsite_sp_offset");
  return ok && verifyOk(
                   module,
                   "module failed verifier after aligned multi-write test");
}

struct EscapedDeadSaveFixture {
  llvm::LLVMContext Context;
  llvm::Module Module;
  llvm::Type *I8;
  llvm::Type *I32;
  llvm::Type *I64;
  llvm::Type *Ptr;
  llvm::GlobalVariable *Rbx;
  llvm::GlobalVariable *Rdi;
  llvm::FunctionCallee Keep;
  llvm::Function *EscapeSink;
  llvm::Function *TargetFunction;
  llvm::BasicBlock *Entry;
  llvm::AllocaInst *Frame;

  EscapedDeadSaveFixture(const char *moduleName, const char *functionName,
                         unsigned argBits, unsigned secondArgBits = 0)
      : Context(), Module(moduleName, Context),
        I8(llvm::Type::getInt8Ty(Context)),
        I32(llvm::Type::getInt32Ty(Context)),
        I64(llvm::Type::getInt64Ty(Context)),
        Ptr(llvm::PointerType::get(Context, 0)),
        Rbx(createRegisterGlobal(Module, "RBX")),
        Rdi(createRegisterGlobal(Module, "RDI")),
        Keep(Module.getOrInsertFunction(
            "notdec.register.native_frame.keep",
            llvm::FunctionType::get(llvm::Type::getVoidTy(Context), {Ptr},
                                    false))) {
    Module.setDataLayout("e-p:64:64");
    EscapeSink = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), {I64}, false),
        llvm::GlobalValue::ExternalLinkage,
        std::string(moduleName) + ".escape_sink", Module);
    llvm::SmallVector<llvm::Type *, 2> argTypes;
    if (argBits != 0) {
      argTypes.push_back(llvm::IntegerType::get(Context, argBits));
    }
    if (secondArgBits != 0) {
      argTypes.push_back(llvm::IntegerType::get(Context, secondArgBits));
    }
    TargetFunction = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(Context), argTypes,
                                false),
        llvm::GlobalValue::InternalLinkage, functionName, Module);
    Entry = llvm::BasicBlock::Create(Context, "entry", TargetFunction);
    llvm::IRBuilder<> builder(Entry);
    Frame = builder.CreateAlloca(llvm::ArrayType::get(I8, 128), nullptr,
                                 "notdec_stack.native");
    builder.CreateCall(Keep, {Frame});
  }

  void attachSingleRegisterParam(unsigned index, unsigned kind,
                                 llvm::StringRef unitName,
                                 unsigned offsetBits, unsigned sizeBits) {
    llvm::Metadata *fields[] = {
        llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(I32, index)),
        llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(I32, kind)),
        llvm::MDString::get(Context, unitName),
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(I32, offsetBits)),
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(I32, sizeBits)),
    };
    llvm::MDNode *entry = llvm::MDNode::get(Context, fields);
    llvm::Metadata *entries[] = {entry};
    TargetFunction->setMetadata("notdec.register.params",
                                llvm::MDNode::get(Context, entries));
  }

  void addEscape(llvm::IRBuilder<> &builder, uint64_t offset) {
    llvm::Value *base =
        builder.CreatePtrToInt(Frame, I64, "frame.base");
    llvm::Value *escaped =
        builder.CreateAdd(base, builder.getInt64(offset), "frame.escape");
    builder.CreateCall(EscapeSink, {escaped});
  }
};

llvm::Value *buildSplitPartialReadRegisterValue(
    llvm::Module &module, llvm::IRBuilder<> &builder,
    llvm::GlobalVariable *highRegister, llvm::Value *low32,
    const char *name) {
  llvm::LLVMContext &context = module.getContext();
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i32, 64, 32);
  partialRead->setMemoryEffects(
      llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
  partialRead->addFnAttr(llvm::Attribute::NoUnwind);
  partialRead->addFnAttr(llvm::Attribute::WillReturn);
  llvm::Value *high = builder.CreateCall(
      partialRead, {highRegister, builder.getInt64(32)},
      llvm::Twine(name) + ".gap_read");
  llvm::Value *highWide =
      builder.CreateZExt(high, i64, llvm::Twine(name) + ".hi.wide");
  llvm::Value *highShifted = builder.CreateShl(
      highWide, builder.getInt64(32), llvm::Twine(name) + ".hi.shl");
  llvm::Value *lowWide =
      builder.CreateZExt(low32, i64, llvm::Twine(name) + ".lo.wide");
  llvm::Value *assembled = builder.CreateOr(highShifted, lowWide, name);
  if (auto *disjoint =
          llvm::dyn_cast<llvm::PossiblyDisjointInst>(assembled)) {
    disjoint->setIsDisjoint(true);
  }
  return assembled;
}

std::map<std::string, std::map<std::string, llvm::APInt>>
makePreservedCalleeSavedMap(llvm::StringRef functionName,
                            std::initializer_list<llvm::StringRef> unitNames,
                            unsigned width = 64) {
  std::map<std::string, std::map<std::string, llvm::APInt>> preserved;
  for (llvm::StringRef unitName : unitNames) {
    preserved[functionName.str()][unitName.str()] =
        llvm::APInt::getAllOnes(width);
  }
  return preserved;
}

unsigned countFrameStoresAtOffset(const llvm::Function &function,
                                  const llvm::AllocaInst *frame,
                                  uint64_t wanted) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    const auto *gep =
        llvm::dyn_cast<llvm::GetElementPtrInst>(store->getPointerOperand());
    if (gep == nullptr || gep->getNumOperands() != 2 ||
        gep->getPointerOperand() != frame) {
      continue;
    }
    const auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == wanted) {
      ++count;
    }
  }
  return count;
}

unsigned countFrameLoadsAtOffset(const llvm::Function &function,
                                 const llvm::AllocaInst *frame,
                                 uint64_t wanted) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    const auto *gep =
        llvm::dyn_cast<llvm::GetElementPtrInst>(load->getPointerOperand());
    if (gep == nullptr || gep->getNumOperands() != 2 ||
        gep->getPointerOperand() != frame) {
      continue;
    }
    const auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == wanted) {
      ++count;
    }
  }
  return count;
}

llvm::StoreInst *findFrameStoreAtOffset(llvm::Function &function,
                                        const llvm::AllocaInst *frame,
                                        uint64_t wanted) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    const auto *gep =
        llvm::dyn_cast<llvm::GetElementPtrInst>(store->getPointerOperand());
    if (gep == nullptr || gep->getNumOperands() != 2 ||
        gep->getPointerOperand() != frame) {
      continue;
    }
    const auto *index = llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == wanted) {
      return store;
    }
  }
  return nullptr;
}

llvm::Metadata *makeRegisterParamEntry(
    llvm::LLVMContext &context, llvm::Type *i32, llvm::Metadata *index,
    unsigned kind, llvm::StringRef unitName, unsigned offsetBits,
    unsigned sizeBits) {
  llvm::Metadata *fields[] = {
      index,
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(i32, kind)),
      llvm::MDString::get(context, unitName),
      llvm::ConstantAsMetadata::get(
          llvm::ConstantInt::get(i32, offsetBits)),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(i32, sizeBits)),
  };
  return llvm::MDNode::get(context, fields);
}

llvm::Value *buildPartialReadSliceValue(
    llvm::Module &module, llvm::IRBuilder<> &builder,
    llvm::GlobalVariable *global, unsigned fullWidth, unsigned readWidth,
    uint64_t readOffset, unsigned exprWidth, uint64_t shift,
    llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *readType = llvm::IntegerType::get(context, readWidth);
  auto *exprType = llvm::IntegerType::get(context, exprWidth);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, readType, fullWidth, readWidth);
  partialRead->setMemoryEffects(
      llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
  partialRead->addFnAttr(llvm::Attribute::NoUnwind);
  partialRead->addFnAttr(llvm::Attribute::WillReturn);
  llvm::Value *read = builder.CreateCall(
      partialRead, {global, builder.getInt64(readOffset)},
      llvm::Twine(name) + ".gap_read");
  llvm::Value *wide = builder.CreateZExt(read, exprType,
                                         llvm::Twine(name) + ".wide");
  if (shift != 0) {
    wide = builder.CreateShl(wide, builder.getInt64(shift),
                             llvm::Twine(name) + ".shl");
  }
  return wide;
}

llvm::Value *buildArgumentSliceValue(llvm::IRBuilder<> &builder,
                                     llvm::Value *arg, unsigned exprWidth,
                                     uint64_t shift, llvm::StringRef name) {
  auto *exprType =
      llvm::IntegerType::get(builder.getContext(), exprWidth);
  llvm::Value *wide =
      builder.CreateZExt(arg, exprType, llvm::Twine(name) + ".wide");
  if (shift != 0) {
    wide = builder.CreateShl(wide, builder.getInt64(shift),
                             llvm::Twine(name) + ".shl");
  }
  return wide;
}

bool expectDeadFrameSaveKept(EscapedDeadSaveFixture &fixture,
                             const char *message,
                             const char *verifyMessage) {
  auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
  auto preserved = makePreservedCalleeSavedMap(
      fixture.TargetFunction->getName(), {"RBX"});
  uint64_t erased =
      notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
          fixture.Module, units, preserved);
  bool ok = expect(erased == 0, message);
  ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) == 1,
               "conservatively kept dead frame save store disappeared");
  ok &= expect(functionReadsRegisterGlobal(*fixture.TargetFunction,
                                           fixture.Rbx),
               "conservatively kept dead frame save lost its RBX read");
  return ok && verifyOk(fixture.Module, verifyMessage);
}

bool testDeadFrameSaveRbxArgumentLeafErased() {
  EscapedDeadSaveFixture fixture("stack-dead-frame-save-rbx-arg",
                                 "dead_frame_save_rbx_arg_callee", 32);
  llvm::IRBuilder<> builder(fixture.Entry);
  llvm::Value *assembled = buildSplitPartialReadRegisterValue(
      fixture.Module, builder, fixture.Rbx,
      fixture.TargetFunction->getArg(0), "rbx.save");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      fixture.I8, fixture.Frame, {builder.getInt64(64)}, "rbx.slot");
  builder.CreateStore(assembled, slot);
  fixture.addEscape(builder, 16);
  builder.CreateRetVoid();
  fixture.attachSingleRegisterParam(
      0,
      /*IntegerRegister=*/0,
      "RBX", 0, 32);

  auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
  auto preserved = makePreservedCalleeSavedMap(
      fixture.TargetFunction->getName(), {"RBX"});
  uint64_t erased =
      notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
          fixture.Module, units, preserved);
  notdec::bin2llvm::interface_rewrite_detail::runInterfaceSimplification(
      fixture.Module);
  bool ok = expect(erased >= 1,
                   "RBX argument-leaf dead frame save was not erased");
  ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) == 0,
               "RBX argument-leaf dead frame save store survived");
  ok &= expect(!functionReadsRegisterGlobal(*fixture.TargetFunction,
                                           fixture.Rbx),
               "RBX argument-leaf dead frame save kept a register read");
  ok &= expect(!hasPartialReadCall(*fixture.TargetFunction),
               "RBX argument-leaf dead frame save kept a gap_read");
  return ok &&
         verifyOk(fixture.Module,
                  "module failed verifier after RBX argument-leaf test");
}

bool testDeadFrameSaveRbxArgumentLeafClosedCycleErased() {
  EscapedDeadSaveFixture fixture("stack-dead-frame-save-rbx-cycle",
                                 "dead_frame_save_rbx_cycle_callee", 32);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(
      fixture.Context, "loop", fixture.TargetFunction);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(
      fixture.Context, "exit", fixture.TargetFunction);
  llvm::Value *entryAssembled = nullptr;
  {
    llvm::IRBuilder<> builder(fixture.Entry);
    entryAssembled = buildSplitPartialReadRegisterValue(
        fixture.Module, builder, fixture.Rbx,
        fixture.TargetFunction->getArg(0), "rbx.cycle.save");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "rbx.cycle.slot");
    builder.CreateStore(entryAssembled, slot);
    builder.CreateBr(loop);
  }
  auto *condition = new llvm::GlobalVariable(
      fixture.Module, llvm::Type::getInt1Ty(fixture.Context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "dead_frame_save_cycle_condition");
  {
    llvm::IRBuilder<> builder(loop);
    llvm::PHINode *phi = builder.CreatePHI(fixture.I64, 2, "rbx.save.phi");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "rbx.cycle.slot");
    builder.CreateStore(phi, slot);
    llvm::Value *reload =
        builder.CreateLoad(fixture.I64, slot, "rbx.cycle.reload");
    llvm::Value *take =
        builder.CreateLoad(llvm::Type::getInt1Ty(fixture.Context), condition,
                           "loop.take");
    builder.CreateCondBr(take, exit, loop);
    phi->addIncoming(entryAssembled, fixture.Entry);
    phi->addIncoming(reload, loop);
  }
  {
    llvm::IRBuilder<> builder(exit);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
  }
  fixture.attachSingleRegisterParam(
      0,
      /*IntegerRegister=*/0,
      "RBX", 0, 32);

  auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
  auto preserved = makePreservedCalleeSavedMap(
      fixture.TargetFunction->getName(), {"RBX"});
  uint64_t erased =
      notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
          fixture.Module, units, preserved);
  notdec::bin2llvm::interface_rewrite_detail::runInterfaceSimplification(
      fixture.Module);
  bool ok = expect(erased >= 1,
                   "RBX argument-leaf dead save cycle was not erased");
  ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) == 0,
               "RBX argument-leaf dead save cycle kept a frame store");
  ok &= expect(countFrameLoadsAtOffset(*fixture.TargetFunction,
                                       fixture.Frame, 64) == 0,
               "RBX argument-leaf dead save cycle kept a frame load");
  ok &= expect(!functionReadsRegisterGlobal(*fixture.TargetFunction,
                                           fixture.Rbx),
               "RBX argument-leaf dead save cycle kept a register read");
  ok &= expect(!hasPartialReadCall(*fixture.TargetFunction),
               "RBX argument-leaf dead save cycle kept a gap_read");
  return ok &&
         verifyOk(fixture.Module,
                  "module failed verifier after RBX argument-leaf cycle test");
}

bool testDeadFrameSaveNarrowArgumentWriteKept() {
  EscapedDeadSaveFixture fixture("stack-dead-frame-save-narrow-arg",
                                 "dead_frame_save_narrow_arg_callee", 32);
  llvm::IRBuilder<> builder(fixture.Entry);
  llvm::Value *slot = builder.CreateInBoundsGEP(
      fixture.I8, fixture.Frame, {builder.getInt64(64)}, "buf.slot");
  builder.CreateStore(fixture.TargetFunction->getArg(0), slot);
  fixture.addEscape(builder, 16);
  builder.CreateRetVoid();
  fixture.attachSingleRegisterParam(
      0,
      /*IntegerRegister=*/0,
      "RBX", 0, 32);

  auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
  auto preserved = makePreservedCalleeSavedMap(
      fixture.TargetFunction->getName(), {"RBX"});
  uint64_t erased =
      notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
          fixture.Module, units, preserved);
  bool ok = expect(erased == 0,
                   "narrow RBX argument write to escaped frame was erased");
  ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) == 1,
               "narrow RBX argument write to escaped frame was lost");
  return ok &&
         verifyOk(fixture.Module,
                  "module failed verifier after narrow RBX argument test");
}

bool testDeadFrameSaveFullWidthPureArgumentWriteKept() {
  EscapedDeadSaveFixture fixture("stack-dead-frame-save-full-arg",
                                 "dead_frame_save_full_arg_callee", 64);
  llvm::IRBuilder<> builder(fixture.Entry);
  llvm::Value *slot = builder.CreateInBoundsGEP(
      fixture.I8, fixture.Frame, {builder.getInt64(64)}, "arg.slot");
  builder.CreateStore(fixture.TargetFunction->getArg(0), slot);
  fixture.addEscape(builder, 16);
  builder.CreateRetVoid();
  fixture.attachSingleRegisterParam(
      0,
      /*IntegerRegister=*/0,
      "RBX", 0, 64);

  auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
  auto preserved = makePreservedCalleeSavedMap(
      fixture.TargetFunction->getName(), {"RBX"});
  uint64_t erased =
      notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
          fixture.Module, units, preserved);
  bool ok = expect(erased == 0,
                   "full-width pure RBX argument write was erased");
  ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) == 1,
               "full-width pure RBX argument write to escaped frame was lost");
  return ok &&
         verifyOk(fixture.Module,
                  "module failed verifier after full RBX argument test");
}

bool testDeadFrameSaveNonPreservedOrMixedArgumentKept() {
  bool ok = true;
  {
    EscapedDeadSaveFixture fixture("stack-dead-frame-save-unpreserved-arg",
                                   "dead_frame_save_unpreserved_arg_callee",
                                   32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *assembled = buildSplitPartialReadRegisterValue(
        fixture.Module, builder, fixture.Rbx,
        fixture.TargetFunction->getArg(0), "rbx.rdi.unpreserved");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "arg.slot");
    builder.CreateStore(assembled, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0,
        /*IntegerRegister=*/0,
        "RDI", 0, 32);
    auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
    auto preserved = makePreservedCalleeSavedMap(
        fixture.TargetFunction->getName(), {"RBX"});
    uint64_t erased =
        notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
            fixture.Module, units, preserved);
    ok &= expect(erased == 0,
                 "non-preserved RDI argument save was mistakenly erased");
    ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                          fixture.Frame, 64) == 1,
                 "non-preserved RDI argument save store was lost");
    ok &= expect(functionReadsRegisterGlobal(*fixture.TargetFunction,
                                             fixture.Rbx),
                 "non-preserved RDI argument save lost RBX read");
    ok &= verifyOk(
        fixture.Module,
        "module failed verifier after non-preserved RDI argument test");
  }
  {
    EscapedDeadSaveFixture fixture("stack-dead-frame-save-mixed-arg",
                                   "dead_frame_save_mixed_arg_callee", 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *assembled = buildSplitPartialReadRegisterValue(
        fixture.Module, builder, fixture.Rbx,
        fixture.TargetFunction->getArg(0), "rbx.rdi.mixed");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "arg.slot");
    builder.CreateStore(assembled, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0,
        /*IntegerRegister=*/0,
        "RDI", 0, 32);
    auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
    auto preserved = makePreservedCalleeSavedMap(
        fixture.TargetFunction->getName(), {"RBX", "RDI"});
    uint64_t erased =
        notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
            fixture.Module, units, preserved);
    ok &= expect(erased == 0,
                 "mixed RBX/RDI argument save was mistakenly erased");
    ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                          fixture.Frame, 64) == 1,
                 "mixed RBX/RDI argument save store was lost");
    ok &= expect(functionReadsRegisterGlobal(*fixture.TargetFunction,
                                             fixture.Rbx),
                 "mixed RBX/RDI argument save lost RBX read");
    ok &= verifyOk(
        fixture.Module,
        "module failed verifier after mixed RBX/RDI argument test");
  }
  return ok;
}

bool testDeadFrameSaveEscapedSlotArgumentLeafKept() {
  EscapedDeadSaveFixture fixture("stack-dead-frame-save-escaped-slot",
                                 "dead_frame_save_escaped_slot_callee", 32);
  llvm::IRBuilder<> builder(fixture.Entry);
  llvm::Value *assembled = buildSplitPartialReadRegisterValue(
      fixture.Module, builder, fixture.Rbx,
      fixture.TargetFunction->getArg(0), "rbx.escaped");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      fixture.I8, fixture.Frame, {builder.getInt64(64)}, "rbx.slot");
  builder.CreateStore(assembled, slot);
  fixture.addEscape(builder, 64);
  builder.CreateRetVoid();
  fixture.attachSingleRegisterParam(
      0,
      /*IntegerRegister=*/0,
      "RBX", 0, 32);

  auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
  auto preserved = makePreservedCalleeSavedMap(
      fixture.TargetFunction->getName(), {"RBX"});
  uint64_t erased =
      notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
          fixture.Module, units, preserved);
  bool ok = expect(erased == 0,
                   "escaped-slot RBX argument save was mistakenly erased");
  ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) == 1,
               "escaped-slot RBX argument save store was lost");
  ok &= expect(functionReadsRegisterGlobal(*fixture.TargetFunction,
                                           fixture.Rbx),
               "escaped-slot RBX argument save lost RBX read");
  return ok &&
         verifyOk(fixture.Module,
                  "module failed verifier after escaped-slot argument test");
}

bool testDeadFrameSaveSplitEntryBypassesKept() {
  bool ok = true;
  {
    EscapedDeadSaveFixture fixture("stack-split-bypass-select",
                                   "split_bypass_select_callee", 64);
    llvm::IRBuilder<> builder(fixture.Entry);
    auto *condition = new llvm::GlobalVariable(
        fixture.Module, llvm::Type::getInt1Ty(fixture.Context), false,
        llvm::GlobalValue::ExternalLinkage, nullptr,
        "split_bypass_select_condition");
    llvm::Value *take = builder.CreateLoad(
        llvm::Type::getInt1Ty(fixture.Context), condition, "take");
    llvm::Value *loaded =
        builder.CreateLoad(fixture.I64, fixture.Rbx, "rbx.entry");
    llvm::Value *selected = builder.CreateSelect(
        take, fixture.TargetFunction->getArg(0), loaded, "bypass.select");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(selected, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    llvm::Metadata *entry = makeRegisterParamEntry(
        fixture.Context, fixture.I32,
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(fixture.I32, 0)),
        /*IntegerRegister=*/0, "RBX", 0, 64);
    llvm::Metadata *entries[] = {entry};
    fixture.TargetFunction->setMetadata(
        "notdec.register.params",
        llvm::MDNode::get(fixture.Context, entries));
    ok &= expectDeadFrameSaveKept(
        fixture,
        "select(arg, load @RBX) split bypass was mistakenly erased",
        "module failed verifier after select split bypass test");
  }
  {
    EscapedDeadSaveFixture fixture("stack-split-bypass-phi",
                                   "split_bypass_phi_callee", 64);
    llvm::BasicBlock *left =
        llvm::BasicBlock::Create(fixture.Context, "left",
                                 fixture.TargetFunction);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(fixture.Context, "right",
                                 fixture.TargetFunction);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(fixture.Context, "merge",
                                 fixture.TargetFunction);
    llvm::IRBuilder<> entryBuilder(fixture.Entry);
    auto *condition = new llvm::GlobalVariable(
        fixture.Module, llvm::Type::getInt1Ty(fixture.Context), false,
        llvm::GlobalValue::ExternalLinkage, nullptr, "split_bypass_phi_cond");
    llvm::Value *take = entryBuilder.CreateLoad(
        llvm::Type::getInt1Ty(fixture.Context), condition, "take");
    entryBuilder.CreateCondBr(take, left, right);
    llvm::IRBuilder<> leftBuilder(left);
    llvm::Value *loaded =
        leftBuilder.CreateLoad(fixture.I64, fixture.Rbx, "rbx.entry");
    leftBuilder.CreateBr(merge);
    llvm::IRBuilder<> rightBuilder(right);
    rightBuilder.CreateBr(merge);
    llvm::IRBuilder<> mergeBuilder(merge);
    llvm::PHINode *phi =
        mergeBuilder.CreatePHI(fixture.I64, 2, "bypass.phi");
    phi->addIncoming(loaded, left);
    phi->addIncoming(fixture.TargetFunction->getArg(0), right);
    llvm::Value *slot = mergeBuilder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {mergeBuilder.getInt64(64)},
        "save.slot");
    mergeBuilder.CreateStore(phi, slot);
    fixture.addEscape(mergeBuilder, 16);
    mergeBuilder.CreateRetVoid();
    llvm::Metadata *entry = makeRegisterParamEntry(
        fixture.Context, fixture.I32,
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(fixture.I32, 0)),
        /*IntegerRegister=*/0, "RBX", 0, 64);
    llvm::Metadata *entries[] = {entry};
    fixture.TargetFunction->setMetadata(
        "notdec.register.params",
        llvm::MDNode::get(fixture.Context, entries));
    ok &= expectDeadFrameSaveKept(
        fixture, "phi(arg, load @RBX) split bypass was mistakenly erased",
        "module failed verifier after phi split bypass test");
  }
  {
    EscapedDeadSaveFixture fixture("stack-split-bypass-zext-or",
                                   "split_bypass_zext_or_callee", 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *loaded =
        builder.CreateLoad(fixture.I64, fixture.Rbx, "rbx.entry");
    llvm::Value *low = builder.CreateTrunc(loaded, fixture.I32, "rbx.low");
    llvm::Value *combined = builder.CreateOr(
        fixture.TargetFunction->getArg(0), low, "bypass.or");
    llvm::Value *wide =
        builder.CreateZExt(combined, fixture.I64, "bypass.zext");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(wide, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    llvm::Metadata *entry = makeRegisterParamEntry(
        fixture.Context, fixture.I32,
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(fixture.I32, 0)),
        /*IntegerRegister=*/0, "RBX", 0, 32);
    llvm::Metadata *entries[] = {entry};
    fixture.TargetFunction->setMetadata(
        "notdec.register.params",
        llvm::MDNode::get(fixture.Context, entries));
    ok &= expectDeadFrameSaveKept(
        fixture,
        "zext(or(arg, trunc(load @RBX))) bypass was mistakenly erased",
        "module failed verifier after zext-or split bypass test");
  }
  {
    EscapedDeadSaveFixture fixture("stack-split-bypass-const",
                                   "split_bypass_const_callee", 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *assembled = buildSplitPartialReadRegisterValue(
        fixture.Module, builder, fixture.Rbx,
        fixture.TargetFunction->getArg(0), "split.const");
    llvm::Value *withConstant =
        builder.CreateOr(assembled, builder.getInt64(1), "split.const.or");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(withConstant, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 32);
    ok &= expectDeadFrameSaveKept(
        fixture,
        "or(split reassembly, nonzero constant) was mistakenly erased",
        "module failed verifier after constant split bypass test");
  }
  {
    EscapedDeadSaveFixture fixture("stack-split-bypass-overlap",
                                   "split_bypass_overlap_callee", 40);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *high = buildPartialReadSliceValue(
        fixture.Module, builder, fixture.Rbx, 64, 40, 24, 64, 24,
        "overlap.hi");
    llvm::Value *low = buildArgumentSliceValue(
        builder, fixture.TargetFunction->getArg(0), 64, 0, "overlap.lo");
    llvm::Value *combined =
        builder.CreateOr(high, low, "overlap.assembled");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(combined, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 40);
    ok &= expectDeadFrameSaveKept(
        fixture, "overlapping split slices were mistakenly erased",
        "module failed verifier after overlapping split slices test");
  }
  {
    EscapedDeadSaveFixture fixture("stack-split-bypass-hole",
                                   "split_bypass_hole_callee", 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *high = buildPartialReadSliceValue(
        fixture.Module, builder, fixture.Rbx, 64, 16, 48, 64, 48,
        "hole.hi");
    llvm::Value *low = buildArgumentSliceValue(
        builder, fixture.TargetFunction->getArg(0), 64, 0, "hole.lo");
    llvm::Value *combined = builder.CreateOr(high, low, "hole.assembled");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(combined, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 32);
    ok &= expectDeadFrameSaveKept(
        fixture, "split reassembly with bit hole was mistakenly erased",
        "module failed verifier after split hole test");
  }
  {
    EscapedDeadSaveFixture fixture("stack-split-bypass-wrong-shift",
                                   "split_bypass_wrong_shift_callee", 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *high = buildPartialReadSliceValue(
        fixture.Module, builder, fixture.Rbx, 64, 32, 32, 64, 16,
        "wrong.shift");
    llvm::Value *low = buildArgumentSliceValue(
        builder, fixture.TargetFunction->getArg(0), 64, 0, "wrong.lo");
    llvm::Value *combined =
        builder.CreateOr(high, low, "wrong.assembled");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(combined, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 32);
    ok &= expectDeadFrameSaveKept(
        fixture, "split reassembly with wrong shl offset was mistakenly erased",
        "module failed verifier after wrong shift split test");
  }
  return ok;
}

bool testDeadFrameSaveZeroConstantOrIdentityErased() {
  bool ok = true;
  // 正例 1：or(and(load @RBX, mask), 0) 中零常量是恒等操作，不能阻止死保存消除。
  {
    EscapedDeadSaveFixture fixture("stack-dead-save-zero-or-masked",
                                   "dead_save_zero_or_masked_callee", 0);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *loaded =
        builder.CreateLoad(fixture.I64, fixture.Rbx, "rbx.entry");
    llvm::Value *masked = builder.CreateAnd(
        loaded, builder.getInt64(0xFFFFFFFFULL), "rbx.masked");
    llvm::Value *withZero =
        builder.CreateOr(masked, builder.getInt64(0), "rbx.or.zero");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(withZero, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();

    auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
    auto preserved = makePreservedCalleeSavedMap(
        fixture.TargetFunction->getName(), {"RBX"});
    uint64_t erased =
        notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
            fixture.Module, units, preserved);
    ok &= expect(
        erased >= 1,
        "or(and(load @RBX, mask), 0) dead frame save was not erased");
    ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                          fixture.Frame, 64) == 0,
                 "or(and(load @RBX, mask), 0) dead frame save store survived");
    ok &= expect(!functionReadsRegisterGlobal(*fixture.TargetFunction,
                                              fixture.Rbx),
                 "or(and(load @RBX, mask), 0) kept an RBX register read");
    ok &= verifyOk(
        fixture.Module,
        "module failed verifier after zero-or masked load test");
  }
  // 正例 2：or(split_reassembly, 0) 仍可直接被原子重组匹配并消除死保存。
  {
    EscapedDeadSaveFixture fixture("stack-dead-save-zero-or-split",
                                   "dead_save_zero_or_split_callee", 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *assembled = buildSplitPartialReadRegisterValue(
        fixture.Module, builder, fixture.Rbx,
        fixture.TargetFunction->getArg(0), "rbx.split.zero");
    llvm::Value *withZero =
        builder.CreateOr(assembled, builder.getInt64(0), "rbx.split.or.zero");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(withZero, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 32);

    auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
    auto preserved = makePreservedCalleeSavedMap(
        fixture.TargetFunction->getName(), {"RBX"});
    uint64_t erased =
        notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
            fixture.Module, units, preserved);
    notdec::bin2llvm::interface_rewrite_detail::runInterfaceSimplification(
        fixture.Module);
    ok &= expect(erased >= 1,
                 "or(split reassembly, 0) dead frame save was not erased");
    ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                          fixture.Frame, 64) == 0,
                 "or(split reassembly, 0) dead frame save store survived");
    ok &= expect(!functionReadsRegisterGlobal(*fixture.TargetFunction,
                                              fixture.Rbx),
                 "or(split reassembly, 0) kept an RBX register read");
    ok &= expect(!hasPartialReadCall(*fixture.TargetFunction),
                 "or(split reassembly, 0) kept a gap_read");
    ok &= verifyOk(
        fixture.Module,
        "module failed verifier after zero-or split reassembly test");
  }
  return ok;
}

bool testDeadFrameSaveOverflowAndSharedDagKept() {
  bool ok = true;
  // 反例 1：深度/节点数超过 64 的 or(1, deep_rbx_or_chain) 预算耗尽必须
  // fail-closed 拒绝，不能放行整条保存链。
  {
    EscapedDeadSaveFixture fixture("stack-dead-save-deep-or",
                                   "dead_save_deep_or_callee", 0);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *chain =
        builder.CreateLoad(fixture.I64, fixture.Rbx, "rbx.deep.load");
    for (unsigned i = 0; i < 70; ++i) {
      chain = builder.CreateOr(chain, builder.getInt64(0), "rbx.deep.or");
    }
    llvm::Value *root =
        builder.CreateOr(builder.getInt64(1), chain, "rbx.deep.root");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(root, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    ok &= expectDeadFrameSaveKept(
        fixture, "deep or chain (>64 nodes) was mistakenly erased fail-open",
        "module failed verifier after deep or overflow test");
  }
  // 反例 2：共享 DAG 含非零常量，visited 去重后仍须检出非零常量并拒绝。
  {
    EscapedDeadSaveFixture fixture("stack-dead-save-shared-dag",
                                   "dead_save_shared_dag_callee", 0);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *loaded =
        builder.CreateLoad(fixture.I64, fixture.Rbx, "rbx.dag.load");
    llvm::Value *shared =
        builder.CreateOr(loaded, builder.getInt64(1), "rbx.dag.shared");
    for (unsigned i = 0; i < 40; ++i) {
      shared = builder.CreateOr(shared, shared, "rbx.dag.diamond");
    }
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    builder.CreateStore(shared, slot);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    ok &= expectDeadFrameSaveKept(
        fixture, "shared DAG with nonzero constant was mistakenly erased",
        "module failed verifier after shared DAG test");
  }
  return ok;
}

bool testDeadFrameSaveSplitEntryTwoArgSlicesWithoutReadKept() {
  EscapedDeadSaveFixture fixture("stack-split-bypass-two-args",
                                 "split_bypass_two_args_callee", 32, 32);
  llvm::IRBuilder<> builder(fixture.Entry);
  llvm::Value *low = buildArgumentSliceValue(
      builder, fixture.TargetFunction->getArg(0), 64, 0, "twoarg.lo");
  llvm::Value *high = buildArgumentSliceValue(
      builder, fixture.TargetFunction->getArg(1), 64, 32, "twoarg.hi");
  llvm::Value *assembled = builder.CreateOr(low, high, "twoarg.or");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
  builder.CreateStore(assembled, slot);
  fixture.addEscape(builder, 16);
  builder.CreateRetVoid();

  llvm::Metadata *entries[] = {
      makeRegisterParamEntry(
          fixture.Context, fixture.I32,
          llvm::ConstantAsMetadata::get(
              llvm::ConstantInt::get(fixture.I32, 0)),
          /*IntegerRegister=*/0, "RBX", 0, 32),
      makeRegisterParamEntry(
          fixture.Context, fixture.I32,
          llvm::ConstantAsMetadata::get(
              llvm::ConstantInt::get(fixture.I32, 1)),
          /*IntegerRegister=*/0, "RBX", 32, 32),
  };
  fixture.TargetFunction->setMetadata(
      "notdec.register.params", llvm::MDNode::get(fixture.Context, entries));

  auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
  auto preserved = makePreservedCalleeSavedMap(
      fixture.TargetFunction->getName(), {"RBX"});
  uint64_t erased =
      notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
          fixture.Module, units, preserved);
  bool ok = expect(
      erased == 0,
      "two argument slices without read leaf were mistakenly erased");
  ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) == 1,
               "two argument slices without read leaf lost their frame store");
  ok &= expect(fixture.TargetFunction->arg_size() == 2,
               "two argument slices without read leaf dropped function args");
  return ok &&
         verifyOk(fixture.Module,
                  "module failed verifier after two argument slices test");
}

enum class RegisterParamMetaNegativeCase {
  FourOperands,
  SixOperands,
  NegativeIndex,
  TooWideIndex,
  DuplicateValidValid,
  DuplicateValidMalformed,
  DuplicateMalformedValid,
  IntegerStackKind,
  ArgWidthMismatch,
};

bool runRegisterParamMetaNegativeCase(RegisterParamMetaNegativeCase mode,
                                      const char *moduleName,
                                      const char *functionName) {
  EscapedDeadSaveFixture fixture(moduleName, functionName, 32);
  llvm::IRBuilder<> builder(fixture.Entry);
  llvm::Value *assembled = buildSplitPartialReadRegisterValue(
      fixture.Module, builder, fixture.Rbx,
      fixture.TargetFunction->getArg(0), "meta.negative");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
  builder.CreateStore(assembled, slot);
  fixture.addEscape(builder, 16);
  builder.CreateRetVoid();

  llvm::LLVMContext &context = fixture.Context;
  llvm::Type *i32 = fixture.I32;
  llvm::Metadata *index0 = llvm::ConstantAsMetadata::get(
      llvm::ConstantInt::get(i32, 0));
  llvm::Metadata *kind0 = llvm::ConstantAsMetadata::get(
      llvm::ConstantInt::get(i32, 0));
  llvm::Metadata *unit = llvm::MDString::get(context, "RBX");
  llvm::Metadata *offset0 = llvm::ConstantAsMetadata::get(
      llvm::ConstantInt::get(i32, 0));
  llvm::Metadata *size32 = llvm::ConstantAsMetadata::get(
      llvm::ConstantInt::get(i32, 32));
  llvm::Metadata *extra0 = llvm::ConstantAsMetadata::get(
      llvm::ConstantInt::get(i32, 0));
  auto makeRawEntry = [&](std::initializer_list<llvm::Metadata *> fields) {
    llvm::SmallVector<llvm::Metadata *, 8> operands(fields);
    return llvm::MDNode::get(context, operands);
  };
  auto validEntry = [&]() -> llvm::Metadata * {
    return makeRegisterParamEntry(context, i32, index0, 0, "RBX", 0, 32);
  };
  llvm::SmallVector<llvm::Metadata *, 4> entries;
  switch (mode) {
  case RegisterParamMetaNegativeCase::FourOperands:
    entries.push_back(makeRawEntry({index0, kind0, unit, offset0}));
    break;
  case RegisterParamMetaNegativeCase::SixOperands:
    entries.push_back(
        makeRawEntry({index0, kind0, unit, offset0, size32, extra0}));
    break;
  case RegisterParamMetaNegativeCase::NegativeIndex: {
    llvm::Metadata *negativeIndex = llvm::ConstantAsMetadata::get(
        llvm::ConstantInt::getSigned(i32, -1));
    entries.push_back(makeRegisterParamEntry(context, i32, negativeIndex, 0,
                                             "RBX", 0, 32));
    break;
  }
  case RegisterParamMetaNegativeCase::TooWideIndex: {
    llvm::Metadata *wideIndex = llvm::ConstantAsMetadata::get(
        llvm::ConstantInt::get(fixture.I64, 1ULL << 32));
    entries.push_back(
        makeRegisterParamEntry(context, i32, wideIndex, 0, "RBX", 0, 32));
    break;
  }
  case RegisterParamMetaNegativeCase::DuplicateValidValid:
    entries.push_back(validEntry());
    entries.push_back(validEntry());
    break;
  case RegisterParamMetaNegativeCase::DuplicateValidMalformed:
    entries.push_back(validEntry());
    entries.push_back(makeRawEntry({index0, kind0, unit, offset0}));
    break;
  case RegisterParamMetaNegativeCase::DuplicateMalformedValid:
    entries.push_back(makeRawEntry({index0, kind0, unit, offset0}));
    entries.push_back(validEntry());
    break;
  case RegisterParamMetaNegativeCase::IntegerStackKind:
    entries.push_back(makeRegisterParamEntry(
        context, i32, index0, /*IntegerStack=*/2,
        "RBX", 0, 32));
    break;
  case RegisterParamMetaNegativeCase::ArgWidthMismatch:
    entries.push_back(
        makeRegisterParamEntry(context, i32, index0, 0, "RBX", 0, 64));
    break;
  }
  fixture.TargetFunction->setMetadata(
      "notdec.register.params", llvm::MDNode::get(context, entries));
  return expectDeadFrameSaveKept(
      fixture, "malformed register params metadata was accepted",
      "module failed verifier after malformed metadata negative test");
}

bool testDeadFrameSaveRegisterParamMetaMalformedKept() {
  bool ok = true;
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::FourOperands,
      "stack-meta-four-operands", "meta_four_operands_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::SixOperands,
      "stack-meta-six-operands", "meta_six_operands_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::NegativeIndex,
      "stack-meta-negative-index", "meta_negative_index_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::TooWideIndex,
      "stack-meta-too-wide-index", "meta_too_wide_index_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::DuplicateValidValid,
      "stack-meta-duplicate-valid", "meta_duplicate_valid_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::DuplicateValidMalformed,
      "stack-meta-duplicate-valid-malformed",
      "meta_duplicate_valid_malformed_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::DuplicateMalformedValid,
      "stack-meta-duplicate-malformed-valid",
      "meta_duplicate_malformed_valid_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::IntegerStackKind,
      "stack-meta-integer-stack", "meta_integer_stack_callee");
  ok &= runRegisterParamMetaNegativeCase(
      RegisterParamMetaNegativeCase::ArgWidthMismatch,
      "stack-meta-arg-width-mismatch", "meta_arg_width_mismatch_callee");
  return ok;
}

bool testDeadFrameSaveVolatileAtomicGuardsKeep() {
  bool ok = true;
  // 未逃逸帧上的 volatile/atomic store 即使无读者也必须保守保留。
  {
    EscapedDeadSaveFixture fixture("stack-dead-save-plain-volatile-atomic",
                                   "dead_save_plain_volatile_atomic_callee",
                                   0);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *volatileSlot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "volatile.slot");
    llvm::StoreInst *volatileStore = builder.CreateStore(
        builder.getInt64(42), volatileSlot);
    volatileStore->setVolatile(true);
    llvm::Value *atomicSlot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(72)}, "atomic.slot");
    llvm::StoreInst *atomicStore =
        builder.CreateStore(builder.getInt64(7), atomicSlot);
    atomicStore->setAtomic(llvm::AtomicOrdering::Monotonic);
    atomicStore->setAlignment(llvm::Align(8));
    builder.CreateRetVoid();
    auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
    auto preserved = makePreservedCalleeSavedMap(
        fixture.TargetFunction->getName(), {"RBX"});
    uint64_t erased =
        notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
            fixture.Module, units, preserved);
    ok &= expect(erased == 0,
                 "plain dead volatile/atomic frame store was erased");
    llvm::StoreInst *volatileAfter = findFrameStoreAtOffset(
        *fixture.TargetFunction, fixture.Frame, 64);
    ok &= expect(volatileAfter != nullptr && volatileAfter->isVolatile(),
                 "plain dead volatile frame store disappeared");
    llvm::StoreInst *atomicAfter = findFrameStoreAtOffset(
        *fixture.TargetFunction, fixture.Frame, 72);
    ok &= expect(atomicAfter != nullptr && atomicAfter->isAtomic(),
                 "plain dead atomic frame store disappeared");
    ok &= verifyOk(fixture.Module,
                   "module failed verifier after plain volatile/atomic test");
  }
  // 逃逸帧上的 volatile / atomic 重组保存 store 必须保守保留。
  for (bool atomic : {false, true}) {
    const char *moduleName = atomic
                                 ? "stack-dead-save-escaped-atomic-save"
                                 : "stack-dead-save-escaped-volatile-save";
    const char *functionName = atomic
                                   ? "dead_save_escaped_atomic_save_callee"
                                   : "dead_save_escaped_volatile_save_callee";
    EscapedDeadSaveFixture fixture(moduleName, functionName, 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *assembled = buildSplitPartialReadRegisterValue(
        fixture.Module, builder, fixture.Rbx,
        fixture.TargetFunction->getArg(0), "escaped.atomicity");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "save.slot");
    llvm::StoreInst *store = builder.CreateStore(assembled, slot);
    if (atomic) {
      store->setAtomic(llvm::AtomicOrdering::Monotonic);
      store->setAlignment(llvm::Align(8));
    } else {
      store->setVolatile(true);
    }
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 32);
    uint64_t erased = 0;
    {
      auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
      auto preserved = makePreservedCalleeSavedMap(
          fixture.TargetFunction->getName(), {"RBX"});
      erased =
          notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
              fixture.Module, units, preserved);
    }
    ok &= expect(erased == 0,
                 "escaped volatile/atomic reassembly save was erased");
    llvm::StoreInst *after =
        findFrameStoreAtOffset(*fixture.TargetFunction, fixture.Frame, 64);
    ok &= expect(after != nullptr &&
                     (atomic ? after->isAtomic() : after->isVolatile()),
                 "escaped volatile/atomic reassembly save disappeared");
    ok &= expect(functionReadsRegisterGlobal(*fixture.TargetFunction,
                                             fixture.Rbx),
                 "escaped volatile/atomic save lost its RBX read");
    ok &= verifyOk(
        fixture.Module,
        "module failed verifier after escaped volatile/atomic save test");
  }
  // 闭环 volatile store 必须保守保留整条保存/恢复环。
  {
    EscapedDeadSaveFixture fixture("stack-dead-save-cycle-volatile",
                                   "dead_save_cycle_volatile_callee", 32);
    llvm::BasicBlock *loop = llvm::BasicBlock::Create(
        fixture.Context, "loop", fixture.TargetFunction);
    llvm::BasicBlock *exit = llvm::BasicBlock::Create(
        fixture.Context, "exit", fixture.TargetFunction);
    llvm::Value *entryAssembled = nullptr;
    {
      llvm::IRBuilder<> builder(fixture.Entry);
      entryAssembled = buildSplitPartialReadRegisterValue(
          fixture.Module, builder, fixture.Rbx,
          fixture.TargetFunction->getArg(0), "cycle.volatile.entry");
      llvm::Value *slot = builder.CreateInBoundsGEP(
          fixture.I8, fixture.Frame, {builder.getInt64(64)},
          "cycle.volatile.slot");
      builder.CreateStore(entryAssembled, slot);
      builder.CreateBr(loop);
    }
    auto *condition = new llvm::GlobalVariable(
        fixture.Module, llvm::Type::getInt1Ty(fixture.Context), false,
        llvm::GlobalValue::ExternalLinkage, nullptr,
        "dead_save_cycle_volatile_condition");
    {
      llvm::IRBuilder<> builder(loop);
      llvm::PHINode *phi =
          builder.CreatePHI(fixture.I64, 2, "cycle.volatile.phi");
      llvm::Value *slot = builder.CreateInBoundsGEP(
          fixture.I8, fixture.Frame, {builder.getInt64(64)},
          "cycle.volatile.slot");
      llvm::StoreInst *loopStore = builder.CreateStore(phi, slot);
      loopStore->setVolatile(true);
      llvm::Value *reload =
          builder.CreateLoad(fixture.I64, slot, "cycle.volatile.reload");
      llvm::Value *take = builder.CreateLoad(
          llvm::Type::getInt1Ty(fixture.Context), condition, "take");
      builder.CreateCondBr(take, exit, loop);
      phi->addIncoming(entryAssembled, fixture.Entry);
      phi->addIncoming(reload, loop);
    }
    {
      llvm::IRBuilder<> builder(exit);
      fixture.addEscape(builder, 16);
      builder.CreateRetVoid();
    }
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 32);
    auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
    auto preserved = makePreservedCalleeSavedMap(
        fixture.TargetFunction->getName(), {"RBX"});
    uint64_t erased =
        notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
            fixture.Module, units, preserved);
    ok &= expect(erased == 0,
                 "closed-cycle volatile save was mistakenly erased");
    ok &= expect(countFrameStoresAtOffset(*fixture.TargetFunction,
                                          fixture.Frame, 64) == 2,
                 "closed-cycle volatile save lost a frame store");
    ok &= expect(countFrameLoadsAtOffset(*fixture.TargetFunction,
                                         fixture.Frame, 64) == 1,
                 "closed-cycle volatile save lost its frame load");
    ok &= expect(functionReadsRegisterGlobal(*fixture.TargetFunction,
                                             fixture.Rbx),
                 "closed-cycle volatile save lost its RBX read");
    ok &= verifyOk(fixture.Module,
                   "module failed verifier after cycle volatile test");
  }
  // 帧 load 的到达写遇到 volatile / atomic store 时必须返回不可证明。
  for (bool atomic : {false, true}) {
    const char *moduleName = atomic
                                 ? "stack-dead-save-reach-atomic-store"
                                 : "stack-dead-save-reach-volatile-store";
    const char *functionName = atomic
                                   ? "dead_save_reach_atomic_store_callee"
                                   : "dead_save_reach_volatile_store_callee";
    EscapedDeadSaveFixture fixture(moduleName, functionName, 32);
    llvm::IRBuilder<> builder(fixture.Entry);
    llvm::Value *assembled = buildSplitPartialReadRegisterValue(
        fixture.Module, builder, fixture.Rbx,
        fixture.TargetFunction->getArg(0), "reach.atomicity");
    llvm::Value *slot64 = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(64)}, "reach.slot");
    llvm::StoreInst *firstStore = builder.CreateStore(assembled, slot64);
    if (atomic) {
      firstStore->setAtomic(llvm::AtomicOrdering::Monotonic);
      firstStore->setAlignment(llvm::Align(8));
    } else {
      firstStore->setVolatile(true);
    }
    llvm::Value *reload =
        builder.CreateLoad(fixture.I64, slot64, "reach.reload");
    llvm::Value *slot72 = builder.CreateInBoundsGEP(
        fixture.I8, fixture.Frame, {builder.getInt64(72)}, "reach.resave.slot");
    builder.CreateStore(reload, slot72);
    fixture.addEscape(builder, 16);
    builder.CreateRetVoid();
    fixture.attachSingleRegisterParam(
        0, /*IntegerRegister=*/0, "RBX", 0, 32);
    auto units = notdec::bin2llvm::collectRegisterUnits(fixture.Module);
    auto preserved = makePreservedCalleeSavedMap(
        fixture.TargetFunction->getName(), {"RBX"});
    uint64_t erased =
        notdec::bin2llvm::interface_rewrite_detail::eraseDeadNativeFrameSaves(
            fixture.Module, units, preserved);
    ok &= expect(erased == 0,
                 "reaching volatile/atomic store let a resave be erased");
    ok &= expect(findFrameStoreAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 64) != nullptr,
                 "reaching volatile/atomic store was deleted");
    ok &= expect(findFrameStoreAtOffset(*fixture.TargetFunction,
                                        fixture.Frame, 72) != nullptr,
                 "resave over volatile/atomic reaching store was erased");
    ok &= verifyOk(
        fixture.Module,
        "module failed verifier after reaching volatile/atomic store test");
  }
  return ok;
}

bool testDeadFrameSaveSplitEntryRealInterfaceChain() {
  // 端到端链路：Phase 3 从入口边界 + `!notdec.register.summary` 生成
  // `%RBX.entry.gap_read` 与 `%RBX.arg` 的位精确重组保存 store；
  // RSI 未知外部尾参显式拉出 RBX 低 32 位形参，不可达块里的 RDI 入口读在
  // SimplifyCFG 后变死，由 DIE 删除 RDI 形参并把 `!notdec.register.params`
  // 中旧的 RBX 槽从 index=1 重排为 index=0；finalize 在 DIE 之后再次执行
  // `eraseDeadNativeFrameSaves`。最终必须无 gap_read/RBX 读，且元数据槽与
  // 唯一存活形参 RBX.arg 精确同步。
  llvm::LLVMContext context;
  llvm::Module module("stack-dead-frame-save-split-real-chain", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "split_real_chain_sink32");
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "split_real_chain_sink64");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false),
      llvm::GlobalValue::ExternalLinkage, "split_real_chain_escape_sink",
      module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *unprotectedCall = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "split_real_chain_unprotected", module);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "split_real_chain_callee",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::BasicBlock *deadBlock =
      llvm::BasicBlock::Create(context, "dead.high", callee);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::CallInst *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64Type, 64, 0, nullptr, "RBX.entry");
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 128), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *slot = builder.CreateInBoundsGEP(
        i8Type, frame, {builder.getInt64(64)}, "rbx.save.slot");
    builder.CreateStore(entryRbx, slot);
    llvm::Value *rbxLowMasked = builder.CreateAnd(
        entryRbx, builder.getInt64(0xFFFFFF00ULL), "rbx.live.mid");
    builder.CreateStore(rbxLowMasked, sink64);
    llvm::Value *base = builder.CreatePtrToInt(frame, i64Type, "frame.base");
    llvm::Value *escaped =
        builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
    builder.CreateCall(escapeSink, {escaped});
    llvm::Value *rbxLow32 = builder.CreateTrunc(
        entryRbx, i32Type, "rbx.tail.low32");
    llvm::Value *rbxTail = builder.CreateZExt(
        rbxLow32, i64Type, "rbx.tail.wide");
    llvm::CallInst *tailCall = builder.CreateCall(unprotectedCall);
    builder.CreateRetVoid();
    notdec::bin2llvm::setNativeRegisterCallsiteId(*tailCall, 5);
    builder.SetInsertPoint(tailCall);
    (void)notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
        llvm::cast<llvm::GlobalVariable>(module.getGlobalVariable("RSI")),
        i64Type, 64, 0, rbxTail, "RSI.tail.call_in", 5);
  }
  {
    llvm::IRBuilder<> deadBuilder(deadBlock);
    llvm::Value *deadRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        deadBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64Type, 64, 0, nullptr, "RBX.dead.entry");
    llvm::Value *deadHigh = deadBuilder.CreateLShr(
        deadRbx, deadBuilder.getInt64(8), "rbx.dead.shift");
    deadBuilder.CreateStore(deadHigh, sink64);
    llvm::Value *deadRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        deadBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
        llvm::cast<llvm::GlobalVariable>(module.getGlobalVariable("RDI")),
        i64Type, 64, 0, nullptr, "RDI.dead.entry");
    llvm::Value *rdiLow = deadBuilder.CreateTrunc(
        deadRdi, i32Type, "rdi.dead.low");
    deadBuilder.CreateStore(rdiLow, sink32);
    deadBuilder.CreateRetVoid();
  }
  auto makeSummaryFact = [&](llvm::StringRef name,
                             llvm::StringRef mayUseMask,
                             llvm::StringRef mayBeDefinedMask) {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "name=" + name.str()),
        llvm::MDString::get(context, "may_use_entry=true"),
        llvm::MDString::get(context,
                            "may_use_entry_mask=" + mayUseMask.str()),
        llvm::MDString::get(context, "may_be_entry=true"),
        llvm::MDString::get(context,
                            "may_be_entry_mask=0xFFFFFFFFFFFFFFFF"),
        llvm::MDString::get(context, "may_be_defined=false"),
        llvm::MDString::get(context,
                            "may_be_defined_mask=" + mayBeDefinedMask.str()),
        llvm::MDString::get(context, "live_out=false"),
    };
    return llvm::MDNode::get(context, fields);
  };
  llvm::Metadata *summaryUnits[] = {
      makeSummaryFact("RBX", "0xFFFFFF00", "0x0"),
      makeSummaryFact("RDI", "0xFFFFFFFF", "0x0"),
  };
  callee->setMetadata("notdec.register.summary",
                      llvm::MDNode::get(context, summaryUnits));
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "split_real_chain_caller",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::CallInst *call = builder.CreateCall(callee);
    builder.CreateRetVoid();
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 9);
    builder.SetInsertPoint(call);
    (void)notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
        llvm::cast<llvm::GlobalVariable>(module.getGlobalVariable("RDI")),
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 1), "RDI.call_in", 9);
    (void)notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rbx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 2), "RBX.call_in", 9);
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "split-entry real chain left boundary nodes");
  callee = module.getFunction("split_real_chain_callee");
  caller = module.getFunction("split_real_chain_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "split-entry real chain functions are missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->arg_size() == 1 &&
                   callee->getArg(0)->getType()->isIntegerTy(32) &&
                   callee->getArg(0)->getName() == "RBX.arg",
               "DIE did not remove the dead RDI param and keep RBX.arg");
  ok &= expect(!hasPartialReadCall(*callee),
               "split-entry real chain kept a partial_read gap_read");
  ok &= expect(!functionReadsRegisterGlobal(*callee, rbx),
               "split-entry real chain kept an RBX register read");
  llvm::AllocaInst *frame = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*callee)) {
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst)) {
      if (alloca->hasName() &&
          alloca->getName().starts_with("notdec_stack.native")) {
        frame = alloca;
        break;
      }
    }
  }
  ok &= expect(frame != nullptr &&
                   countFrameStoresAtOffset(*callee, frame, 64) == 0,
               "split-entry dead frame save store survived the real chain");
  llvm::MDNode *params = callee->getMetadata("notdec.register.params");
  bool metadataSynced = params != nullptr && params->getNumOperands() == 1;
  if (metadataSynced) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(
        params->getOperand(0).get());
    metadataSynced = entry != nullptr && entry->getNumOperands() == 5;
    if (metadataSynced) {
      auto readIndex = [](const llvm::MDOperand &operand) -> unsigned {
        auto *constant =
            llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(operand.get());
        auto *integer = constant != nullptr
                            ? llvm::dyn_cast_or_null<llvm::ConstantInt>(
                                  constant->getValue())
                            : nullptr;
        return integer != nullptr
                   ? static_cast<unsigned>(integer->getZExtValue())
                   : ~0u;
      };
      auto *unitNameText =
          llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(2).get());
      metadataSynced =
          readIndex(entry->getOperand(0)) == 0 &&
          readIndex(entry->getOperand(1)) == 0 && unitNameText != nullptr &&
          unitNameText->getString() == "RBX" &&
          readIndex(entry->getOperand(3)) == 0 &&
          readIndex(entry->getOperand(4)) == 32;
    }
  }
  ok &= expect(metadataSynced,
               "DIE metadata remap did not reindex RBX to arg 0");
  llvm::CallInst *call = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (candidate->getCalledFunction() == callee) {
        call = candidate;
        break;
      }
    }
  }
  ok &= expect(call != nullptr && call->arg_size() == 1,
               "caller call site was not synchronized with DIE param prune");
  return ok &&
         verifyOk(module,
                  "module failed verifier after split-entry real chain test");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testPhiIncomingMatchesPredecessors();
  ok &= testX87StackReturnBecomesX86Fp80ReturnSlot();
  ok &= testDeadFrameSpillPartialReadCreatesNoEntryParam();
  ok &= testLiveFrameSpillPartialReadKeepsValue();
  ok &= testDirectionFlagIsZeroAtBoundaries();
  ok &= testI386AlignedStackPointerOutgoingArgIsBound();
  ok &= testI386NativeFrameOutgoingStackArgIsBound();
  ok &= testI386NativeFrameLoadDoesNotBecomeStackInput();
  ok &= testTrimmedInternalStackInputDoesNotLeaveBindingWarning();
  ok &= testI386NegativeEspLoadDoesNotBecomeStackInput();
  ok &= testI386AlignedEspLoadDoesNotBecomeStackInput();
  ok &= testX64AlignedRspLoadDoesNotBecomeStackInput();
  ok &= testKnownErrnoLocationReturnUsesI386DataLayout();
  ok &= testCallArgUsesPartialRangeRead();
  ok &= testStaticRspStackRewriteKeepsSavedRegisterEvidence();
  ok &= testFramePointerLoadFeedsStackRewriteWithoutGlobalIgnore();
  ok &= testFramePointerRewriteDoesNotHideRbpRegisterFlow();
  ok &= testSummarySSARemovesDeadStackFrameStore();
  ok &= testNativeFrameContentStoreSurvivesSummarySSA();
  ok &= testStackFrameAddressPassedToCallIsLocalized();
  ok &= testLateStackCleanupReusesExistingNativeFrameAlloca();
  ok &= testLateStackIntegerAccessReusesDominatedFrameSlot();
  ok &= testStackCanaryCheckIsRemoved();
  ok &= testStackCanaryXorRegisterStoreIsRemoved();
  ok &= testStackCanaryXorRegisterStoreKeptWhenRead();
  ok &= testI386GsStackCanaryCheckIsRemoved();
  ok &= testAArch64GlobalStackCanaryCheckIsRemoved();
  ok &= testAArch64DualZeroFlagCanaryVariantIsRemoved();
  ok &= testAArch64CanaryFailBlockExternalGlobalStoreIsKept();
  ok &= testDeadStackCanaryFailThunkIsRemoved();
  ok &= testStackCanaryPrologueSaveIsRemoved();
  ok &= testStackCanaryZextConditionIsRemoved();
  ok &= testStackCanaryMaskedSavedLoadIsRemoved();
  ok &= testStackCanaryFailSideEffectIsKept();
  ok &= testStackCanaryWrongFsOffsetIsKept();
  ok &= testRawRspStackCanaryCheckIsRemovedAfterStackCleanup();
  ok &= testRawRspZfStackCanaryCheckIsRemoved();
  ok &= testPhiFsBaseStackCanaryCheckIsRemoved();
  ok &= testZeroBaseStackCanaryCheckIsKept();
  ok &= testSharedFailStackCanaryChecksAreRemoved();
  ok &= testMixedFailPredecessorKeepsNonCanaryFailPath();
  ok &= testPhiFsCanaryAddressStackCanaryCheckIsRemoved();
  ok &= testSelfPhiFsCanaryAddressStackCanaryCheckIsRemoved();
  ok &= testSelfPhiFsBaseStackCanaryCheckIsRemoved();
  ok &= testKnownSqrtlUsesLongDoubleStackAndSt0();
  ok &= testKnownSqrtlTailJumpUsesEntryStackOffsetAndPreservesTailMarker();
  ok &= testFramePointerLoadFoldsAcrossLoop();
  ok &= testFramePointerLoadAfterRestoreIsKept();
  ok &= testTwoFramePointerSettersAreNotFolded();
  ok &= testStackCanarySubWithCfOfFlagsIsFullyRemoved();
  ok &= testOrphanPrologueCanaryStoreIsErasedWithoutEpilogueCheck();
  ok &= testOrphanCanaryCrossAddressSpaceUseKeepsCanaryStore();
  ok &= testPtrToIntFrameOffsetDoesNotBlockOrphanCanaryCleanup();
  ok &= testStackCanarySavedStoreMatchesAcrossFramePointerLoads();
  ok &= testBitReassembledFrameAddressKeepsOrphanCanaryCleanup();
  ok &= testStackCanarySavedStoreMatchesAcrossStackPointerLoads();
  ok &= testStackCanaryFailBlockWithX87PopIsRemoved();
  ok &= testPhiLoadOfNonOverlappingFrameSlotAllowsOrphanCanaryCleanup();
  ok &= testStackAddressAnalysisHandlesLoopAndConflictingJoin();
  ok &= testStackCanaryTailCallExternalClobbersFlagsAndScratchRegister();
  ok &= testGccPrologueZeroedOrphanCanaryCleanedDespiteDynamicLocalArray();
  ok &= testStackAddressAnalysisLeaveRestoresSecondPrologue();
  ok &= testDynamicAlignedStackFrameIsLocalized();
  ok &= testAlignedStackFrameCanaryIsRemoved();
  ok &= testDynamicAlignedStackSkippedWhenEntryBelowPreAlign();
  ok &= testDynamicAlignedStackSkippedOnNonNegativeAccess();
  ok &= testFrameTailSentinelIsRewrittenInCleanup();
  ok &= testFrameTailSentinelEscapeIsKept();
  ok &= testLiveCanaryDiffStoreIsZeroedOnSuccess();
  ok &= testSingleUserNonEntryOrphanCanaryStoreIsErased();
  ok &= testSingleUserOrphanCanaryStoreKeptWhenSlotIsRead();
  ok &= testOrphanCanaryStoreKeptWhileStackCheckFailRemains();
  ok &= testFailOnlyWrapperBlocksOrphanCanaryCleanup();
  ok &= testAliasAndPointerCastFailCallsKeepOrphanCanaryStore();
  ok &= testIntToPtrFrameSlotCanaryCheckIsRemoved();
  ok &= testTruncatedPtrToIntZExtCanarySlotIsRejected();
  ok &= testTruncatedPtrToIntZExtCanarySlotWithoutAddIsRejected();
  ok &= testNarrowCanaryStoreDoesNotPairWithWideLoad();
  ok &= testSamePointerNarrowCanaryStoreDoesNotPairWithWideLoad();
  ok &= testSecondActiveCanarySlotLoadKeepsPrologueStore();
  ok &= testExplicitCanarySlotOverwritePreventsPairing();
  ok &= testUnreachableCanaryCheckKeepsReachablePrologueStore();
  ok &= testMatchedCanaryStoreErasedWithDynamicLocalArrayRead();
  ok &= testMatchedCanaryStoreErasedWithNotdecRegBoundaryAndPhiEscape();
  ok &= testMatchedCanaryStoreKeepsExplicitSlotLoadReaders();
  ok &= testMatchedCanaryStoreErasedWithOnePastEndSentinelPointer();
  ok &= testStackClashLoopExitOrphanCanaryStoreIsErased();
  ok &= testStackClashLoopUnreachableExitKeepsCanaryStore();
  ok &= testStackClashLoopExitOverlappingLoadKeepsCanaryStore();
  ok &= testStackClashLoopExitInvalidShapeKeepsCanaryStore();
  ok &= testStackClashLoopExitExactOffsetCrossover();
  ok &= testStackClashLoopExitDirectIntPhiPathIsResolved();
  ok &= testStackClashLoopExitOrphanCanaryErasedAfterCheckRemovedMetadata();
  ok &= testStackClashLoopExitOrphanCanaryErasedWithRawSpMetadata();
  ok &= testStackClashIntegerIntToPtrOrphanCanaryErased();
  ok &= testStackClashIntegerIntToPtrOverlapLoadKeepsCanaryStore();
  ok &= testStackClashIntegerProbeCrossAddressSpaceKeepsCanaryStore();
  ok &= testStackClashI32WrappedProbeAddressKeepsCanaryStore();
  ok &= testOrphanCanaryI32WrappedPointerLoadKeepsCanaryStore();
  ok &= testStackClashIntegerCallEscapeKeepsCanaryStore();
  ok &= testStackClashMergePhiOverlapLoadKeepsCanaryStore();
  ok &= testStackClashMergePhiCallEscapeKeepsCanaryStore();
  ok &= testStackClashLcssaPhiOverlapLoadKeepsCanaryStore();
  ok &= testMatchedCanaryStoreKeptByWrappedLoopLoad();
  ok &= testStackClashWrappedLoopLoadKeepsOrphanCanaryStore();
  ok &= testStackClashWrappedLoopCallEscapeKeepsOrphanCanaryStore();
  ok &= testI32WrappedRegisterOffsetLoadKeepsCanaryCheck();
  ok &= testMatchedCanaryStoreKeptByDeepGepChainActiveLoad();
  ok &= testI32WrappedAndIntToPtrLoadKeepsCanaryCheck();
  ok &= testStackClashLoopExitDynamicLoadKeepsOrphanCanaryWithoutMetadata();
  ok &= testStackClashLoopExitSlotMetadataOffsetMismatchKeepsOrphanCanary();
  ok &= testStackClashLoopExitRawSpMetadataMultipleCandidatesKeepsOrphanCanary();
  ok &= testStackClashLoopExitEmptyMetadataKeepsOrphanCanary();
  ok &= testStackClashLoopExitMetadataRespectsOverlapAndFailCall();
  ok &= testStackClashLoopExitCanaryCheckAndStoreRemovedInOneRun();
  ok &= testStackClashConstantAllocaIsRewritten();
  ok &= testStackClashConstantSharedProbeAddrAddIsRewritten();
  ok &= testStackClashProbeLoopAllocaIsRewritten();
  ok &= testStackClashProbeLoopRealO3FormsAreRewritten();
  ok &= testStackClashProbeLoopTailPartialWriteIsRewritten();
  ok &= testStackClashDynamicAllocaGuardsSkip();
  ok &= testNonEscapingNativeFrameSlotsAreSplitAndPromoted();
  ok &= testNonEscapingNativeFrameOverlappingSlotKeptInFrame();
  ok &= testEscapingNativeFrameIsNeverSplit();
  ok &= testDynamicGepNativeFrameIsNeverSplit();
  ok &= testPtrToIntRoundTripNativeFrameSlotsAreSplitAndPromoted();
  ok &= testAlignedNonEscapingFrameSlotsAreSplitAndPromoted();
  ok &= testEscapingNativeFrameWithExternalCallIsNeverSplit();
  ok &= testOverlappingMixedWidthFrameSlotGroupKeptWhileCleanSlotSplit();
  ok &= testAddrSpaceCastNativeFrameIsNeverSplit();
  ok &= testSelfStoringNativeFrameIsNeverSplit();
  ok &= testAlignedNonEscapingFrameSlotSplitPreservesAlignment();
  ok &= testAlignedFramePrologueReturnAddressSaveIsRemoved();
  ok &= testAlignedFramePrologueReturnAddressSaveNegativeCases();
  ok &= testSingleAddressSpaceDeepArithmeticChainCanaryCleanup();
  ok &= testMultiAddressSpaceDeepArithmeticChainKeepsCanaryStore();
  ok &= testNativeFrameAddressSpaceUtilities();
  ok &= testHiddenAddrSpaceCastInNonPointerGlobalInitializer();
  ok &= testGlobalIFuncResolverHiddenAddrSpaceCast();
  ok &= testTypedAttributeContainsForeignAddressSpace();
  ok &= testNestedConstantStructHiddenAddrSpaceCast();
  ok &= testCanaryEpilogueDummyPopBeforeTailCallRemoved();
  ok &= testCanaryEpilogueDummyPopBeforeDirectRetRemoved();
  ok &= testCanaryEpilogueDummyPopMultiPredecessorKept();
  ok &= testCanaryEpilogueDummyPopStoreBeforePopOrRegReadAfterKept();
  ok &= testCanaryEpilogueDummyPopSharedRetPhiPseudoProbeRemoved();
  ok &= testCanaryEpilogueDummyPopOverwrittenRaxRemoved();
  ok &= testCanaryEpilogueDummyPopReclamationShapeKept();
  ok &= testCanaryEpilogueDummyPopCheckBlockStoreKept();
  ok &= testCanaryEpilogueDummyPopIndirectObservationKept();
  ok &= testCanaryEpilogueDummyPopRaxTailCallKept();
  ok &= testCanaryEpilogueDummyPopSubregisterCalleeSavedKept();
  ok &= testCanaryEpilogueDummyPopSharedGepKept();
  ok &= testCanaryEpilogueDummyPopMaskedCompareKept();
  ok &= testCanaryEpilogueDummyPopRemovedFrameAllocaSafe();
  ok &= testCanaryEpilogueDummyPopInstAfterTailCallKept();
  ok &= testNativeMetadataMatchesRegister();
  ok &= testNativeDecomposeAffineInt();
  ok &= testDrapAlignedFrameOutgoingStackArgsEndToEnd();
  ok &= testDrapAlignedFrameMultiWriteStackArgLoadsThroughFrame();
  ok &= testDrapAlignedFrameCalleeSavedOutgoingArgObserved();
  ok &= testDrapAlignedFrameOutgoingArgObservedAcrossCall();
  ok &= testDrapAlignedFramePhase1StackEvidenceCaptured();
  ok &= testDualNativeAndAlignedFrameCallsiteIsolation();
  ok &= testAlignedFrameTailCallHasNoCallsiteSpMetadata();
  ok &= testReadNativeCallsiteSpOffsetAlignedIsolation();
  ok &= testDeadFrameSaveRbxArgumentLeafErased();
  ok &= testDeadFrameSaveRbxArgumentLeafClosedCycleErased();
  ok &= testDeadFrameSaveNarrowArgumentWriteKept();
  ok &= testDeadFrameSaveFullWidthPureArgumentWriteKept();
  ok &= testDeadFrameSaveNonPreservedOrMixedArgumentKept();
  ok &= testDeadFrameSaveEscapedSlotArgumentLeafKept();
  ok &= testDeadFrameSaveSplitEntryBypassesKept();
  ok &= testDeadFrameSaveZeroConstantOrIdentityErased();
  ok &= testDeadFrameSaveOverflowAndSharedDagKept();
  ok &= testDeadFrameSaveSplitEntryTwoArgSlicesWithoutReadKept();
  ok &= testDeadFrameSaveRegisterParamMetaMalformedKept();
  ok &= testDeadFrameSaveVolatileAtomicGuardsKeep();
  ok &= testDeadFrameSaveSplitEntryRealInterfaceChain();
  return ok ? 0 : 1;
}
