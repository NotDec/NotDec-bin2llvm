#include "RegisterTestHarness.h"

#include "../lib/passes/register/RegisterModel.h"
#include "../lib/passes/register/CalleeSavedSaveAnalysis.h"

#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/BDCE.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"

#include <functional>
#include <set>

namespace notdec::bin2llvm {
struct DeadInterfaceEliminationSummary {
  uint64_t Rounds = 0;
  uint64_t FunctionsRewritten = 0;
  uint64_t DeadReturnFieldsRemoved = 0;
  uint64_t DeadScalarReturnsRemoved = 0;
  uint64_t DeadParamsRemoved = 0;
};

struct DeadInterfaceEliminationOptions {
  bool Sound = false;
  const std::set<std::string> *ForcedExternalAbiFunctions = nullptr;
  const std::set<std::string> *ForcedInternalAbiFunctions = nullptr;
  const std::set<std::string> *PinnedFunctionNames = nullptr;
  const std::set<std::string> *AbiOutputRegisters = nullptr;
  unsigned MaxRounds = 8;
};

DeadInterfaceEliminationSummary runDeadInterfaceElimination(
    llvm::Module &module, const DeadInterfaceEliminationOptions &options,
    const std::function<void(llvm::Module &)> &simplifyCallback);
} // namespace notdec::bin2llvm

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

bool functionHasRegisterRead(const llvm::Function &function,
                             llvm::GlobalVariable *global) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == global) {
        return true;
      }
      continue;
    }
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
              partial = notdec::bin2llvm::parseNativeRegisterPartialRead(
                  *call)) {
        if (partial->Global == global) {
          return true;
        }
      }
    }
  }
  return false;
}

unsigned countRegisterReadsOfGlobalInFunction(const llvm::Function &function,
                                              llvm::GlobalVariable *global) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == global) {
        ++count;
      }
      continue;
    }
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
              partial = notdec::bin2llvm::parseNativeRegisterPartialRead(
                  *call)) {
        if (partial->Global == global) {
          ++count;
        }
      }
    }
  }
  return count;
}

unsigned countCallInsForRegister(llvm::Function &function,
                                 llvm::GlobalVariable *global) {
  unsigned count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info &&
        info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
        info->Global == global) {
      ++count;
    }
  }
  return count;
}

bool valueDerivedFromCall(const llvm::Value *value,
                          const llvm::CallBase *call) {
  llvm::SmallVector<const llvm::Value *, 16> worklist{value};
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    const llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (current == call) {
      return true;
    }
    const auto *inst = llvm::dyn_cast<llvm::Instruction>(current);
    if (inst == nullptr || llvm::isa<llvm::CallBase>(inst)) {
      continue;
    }
    for (const llvm::Use &operand : inst->operands()) {
      worklist.push_back(operand.get());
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

std::string maskHex(const llvm::APInt &mask) {
  if (mask.getBitWidth() == 0 || mask.isZero()) {
    return "0x0";
  }
  llvm::SmallVector<char, 32> text;
  mask.toStringUnsigned(text, 16);
  return "0x" + std::string(text.begin(), text.end());
}

void overrideRegisterSummaryMasks(llvm::Function &function,
                                  llvm::StringRef unitName,
                                  const llvm::APInt &mayUseEntryMask,
                                  const llvm::APInt &mayBeEntryMask,
                                  const llvm::APInt &mayBeDefinedMask) {
  llvm::LLVMContext &context = function.getContext();
  std::vector<llvm::Metadata *> units;
  if (llvm::MDNode *summary =
          function.getMetadata("notdec.register.summary")) {
    for (const llvm::MDOperand &operand : summary->operands()) {
      auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
      if (node == nullptr) {
        continue;
      }
      llvm::StringRef name;
      for (const llvm::MDOperand &field : node->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(field.get());
        if (text != nullptr && text->getString().starts_with("name=")) {
          name = text->getString().drop_front(5);
          break;
        }
      }
      if (name != unitName) {
        units.push_back(node);
      }
    }
  }
  auto booleanField = [](llvm::StringRef name, const llvm::APInt &mask) {
    return (name + (mask.isZero() ? "=false" : "=true")).str();
  };
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "name=" + unitName.str()),
      llvm::MDString::get(context,
                          booleanField("may_use_entry", mayUseEntryMask)),
      llvm::MDString::get(
          context, "may_use_entry_mask=" + maskHex(mayUseEntryMask)),
      llvm::MDString::get(context,
                          booleanField("may_be_entry", mayBeEntryMask)),
      llvm::MDString::get(
          context, "may_be_entry_mask=" + maskHex(mayBeEntryMask)),
      llvm::MDString::get(context,
                          booleanField("may_be_defined", mayBeDefinedMask)),
      llvm::MDString::get(
          context, "may_be_defined_mask=" + maskHex(mayBeDefinedMask)),
      llvm::MDString::get(context, "live_out=false"),
  };
  units.push_back(llvm::MDNode::get(context, fields));
  function.setMetadata("notdec.register.summary",
                       llvm::MDNode::get(context, units));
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

// O2 chcon::diropen 形态：内部变参 callee 固定 2 参（RDI/RSI），flags 在
// RDX 里算完后 `mov %edx,%esi`（lifter 直接复用 SSA 值）搬进固定参 RSI。
// Phase 1 仍会为 RDX 发 call_in（本地定义、pending 检查看不到 reload），接口
// 重建必须识别出 RDX 的槽与固定参 RSI 是同一个 SSA 值，裁掉这个尾部已消费
// 的中转寄存器，只传 2 个固定参数。
bool testInternalVarArgDropsConsumedGpTail() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-consumed-tail", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "diropen_open_safer");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_diropen_consumed", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, fixture.Rdi, llvm::ConstantInt::get(i64Type, 4096),
                "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, fixture.Rdx, "RDX", "edx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64Type, 0x90900), "flags");
  storeRegister(builder, fixture.Rdx, flags, "RDX");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  caller = module.getFunction("caller_diropen_consumed");
  unsigned rdxCallIns =
      caller == nullptr ? 0 : countCallInsForRegister(*caller, fixture.Rdx);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_diropen_consumed");
  llvm::Function *callee = module.getFunction("diropen_open_safer");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "diropen_open_safer") : nullptr;
  bool ok =
      expect(rdxCallIns == 1,
             "diropen fixture did not emit the RDX call_in tail to trim");
  ok &= expect(caller != nullptr && callee != nullptr && call != nullptr,
               "diropen internal vararg callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "diropen internal vararg did not keep two fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "diropen consumed RDX tail was passed as a third vararg");
  ok &= expect(call == nullptr || !hasRegisterLoad(*caller, "RDX"),
               "diropen consumed RDX tail left a register read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after internal vararg consumed tail test");
}

// 反例：已消费的 RDX 后面还有 RCX 的新值。尾部裁剪只能作用于连续尾部，
// RCX 是真实变参，RDX 也保持原样，调用点应为 2 固定 + 2 变参。
bool testInternalVarArgKeepsConsumedTailBeforeNewTail() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-consumed-before-new", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "diropen_open_safer");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_diropen_new_tail", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, fixture.Rdi, llvm::ConstantInt::get(i64Type, 4096),
                "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, fixture.Rdx, "RDX", "edx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64Type, 0x90900), "flags");
  storeRegister(builder, fixture.Rdx, flags, "RDX");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, rcx, llvm::ConstantInt::get(i64Type, 7), "RCX");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  caller = module.getFunction("caller_diropen_new_tail");
  unsigned rdxCallIns =
      caller == nullptr ? 0 : countCallInsForRegister(*caller, fixture.Rdx);
  unsigned rcxCallIns =
      caller == nullptr || rcx == nullptr
          ? 0
          : countCallInsForRegister(*caller, rcx);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  caller = module.getFunction("caller_diropen_new_tail");
  llvm::Function *callee = module.getFunction("diropen_open_safer");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "diropen_open_safer") : nullptr;
  bool ok = expect(rdxCallIns == 1 && rcxCallIns == 1,
                   "diropen new-tail fixture did not emit both GP call_ins");
  ok &= expect(caller != nullptr && callee != nullptr && call != nullptr,
               "diropen internal vararg callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "diropen internal vararg did not keep two fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 4,
               "diropen trailing-trim rule dropped a real RCX vararg");
  return ok && verifyOk(
                   module,
                   "module failed verifier after internal vararg new tail test");
}

// 反例：RDX 是独立计算的值（与固定参 RSI 的 SSA 值不同），也没有被别处消费，
// 必须保留为第 3 个变参。
bool testInternalVarArgKeepsIndependentComputedTail() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-independent-tail", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "diropen_open_safer");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_diropen_independent_tail",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, fixture.Rdi, llvm::ConstantInt::get(i64Type, 4096),
                "RDI");
  llvm::Value *rsiEntry = loadRegister(builder, fixture.Rsi, "RSI", "esi.entry");
  llvm::Value *flags = builder.CreateOr(
      rsiEntry, llvm::ConstantInt::get(i64Type, 0x90900), "flags");
  storeRegister(builder, fixture.Rdx, flags, "RDX");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  caller = module.getFunction("caller_diropen_independent_tail");
  unsigned rdxCallIns =
      caller == nullptr ? 0 : countCallInsForRegister(*caller, fixture.Rdx);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  caller = module.getFunction("caller_diropen_independent_tail");
  llvm::Function *callee = module.getFunction("diropen_open_safer");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "diropen_open_safer") : nullptr;
  bool ok = expect(rdxCallIns == 1,
                   "diropen independent-tail fixture did not emit RDX call_in");
  ok &= expect(caller != nullptr && callee != nullptr && call != nullptr,
               "diropen internal vararg callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "independent RDX vararg was dropped by the trailing-trim rule");
  return ok && verifyOk(
                    module,
                    "module failed verifier after internal vararg independent tail test");
}

// 正例（O0 sort::dup_safer_flag 形态）：固定参 RSI 由 `and + icmp eq +
// select` 算出，真实变参 RDX=3 在 RDX 槽，尾槽 RCX 只是同一条件链里的 and
// 中间值。RCX 是尾部连续 scratch，应被裁掉，同时保留前面真实的 RDX=3。
bool testInternalVarArgDropsFixedArgConditionScratchTail() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-condition-scratch", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "condition_scratch_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_condition_scratch", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *mask =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 524288), "mask");
  llvm::Value *isZero = builder.CreateICmpEQ(
      mask, llvm::ConstantInt::get(i64Type, 0), "mask.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 0),
      llvm::ConstantInt::get(i64Type, 1030), "flags");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rdx,
                llvm::ConstantInt::get(i64Type, 3), "RDX");
  storeRegister(builder, rcx, mask, "RCX");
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

  caller = module.getFunction("caller_condition_scratch");
  llvm::Function *callee = module.getFunction("condition_scratch_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "condition_scratch_callee")
                        : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "condition-scratch internal vararg callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "condition-scratch callee lost fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "fixed-argument condition scratch tail was not trimmed");
  if (call != nullptr && call->arg_size() == 3) {
    auto *tail = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(2));
    ok &= expect(tail != nullptr && tail->getSExtValue() == 3,
                 "condition-scratch trim dropped the real RDX vararg");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after condition scratch tail test");
}

// 正例（Os/shred::direct_mode 形态）：RDX 是真实的 select 计算变参，RCX 是
// 同一条 select 计算链里的另一分支 `or %fd, 16384` 残留；只裁末尾 RCX。
bool testInternalVarArgDropsSelectArmScratchTail() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-select-arm", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "select_arm_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_select_arm", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *withDirect =
      builder.CreateOr(raw, llvm::ConstantInt::get(i64Type, 16384),
                       "direct.flags");
  llvm::Value *withoutDirect =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 2147467263),
                        "nondirect.flags");
  llvm::Value *cond = builder.CreateICmpEQ(
      raw, llvm::ConstantInt::get(i64Type, 0), "raw.zero");
  llvm::Value *selected =
      builder.CreateSelect(cond, withoutDirect, withDirect, "selected.flags");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi,
                llvm::ConstantInt::get(i64Type, 4), "RSI");
  storeRegister(builder, fixture.Rdx, selected, "RDX");
  storeRegister(builder, rcx, withDirect, "RCX");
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

  caller = module.getFunction("caller_select_arm");
  llvm::Function *callee = module.getFunction("select_arm_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "select_arm_callee") : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "select-arm internal vararg callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "select-arm callee lost fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "select-arm scratch tail was not trimmed from the end");
  return ok && verifyOk(
                   module,
                   "module failed verifier after select arm scratch test");
}

// 正例（O0 chcon::diropen 形态）：固定参 flags 先经 select 计算并 spill 到
// 局部栈槽；尾槽 RDX 是条件 `and` 中间量、RCX 是 select 两常量分支的差异
// 常量 0x20000（cmovne 残留）。两个尾部 GP scratch 都应裁掉，调用点只剩 2
// 个固定参数。
bool testInternalVarArgDropsSelectDifferenceConstantScratchTail() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-select-diff-const", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "select_diff_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_select_diff", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *condBit =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 16), "cond.bit");
  llvm::Value *isZero = builder.CreateICmpEQ(
      condBit, llvm::ConstantInt::get(i64Type, 0), "cond.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 592128),
      llvm::ConstantInt::get(i64Type, 723200), "flags");
  llvm::AllocaInst *slot =
      builder.CreateAlloca(i64Type, nullptr, "flags.slot");
  builder.CreateStore(flags, slot);
  llvm::Value *loadedFlags = builder.CreateLoad(i64Type, slot, "flags.load");
  // 0x20000 必须真正作为固定实参计算链上的整数常量操作数出现（provenance）。
  llvm::Value *diffProbe =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 131072),
                        "diff.probe");
  llvm::Value *fixedFlags =
      builder.CreateXor(loadedFlags, diffProbe, "fixed.flags");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, fixedFlags, "RSI");
  storeRegister(builder, fixture.Rdx, condBit, "RDX");
  storeRegister(builder, rcx, llvm::ConstantInt::get(i64Type, 131072),
                "RCX");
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

  caller = module.getFunction("caller_select_diff");
  llvm::Function *callee = module.getFunction("select_diff_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "select_diff_callee") : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "select-diff internal vararg callsite disappeared");
  ok &= expect(callee != nullptr &&
                   callee->getFunctionType()->getNumParams() == 2,
               "select-diff callee lost fixed parameters");
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "select-difference constant scratch tails were not trimmed");
  return ok && verifyOk(
                   module,
                   "module failed verifier after select-diff scratch test");
}

// 反例：scratch 形态的 RDX 后面还有独立新变参 RCX=7 时，尾部裁剪必须立刻
// 停止，RDX 与 RCX 都保留（不能因为 RDX 是条件链中间量就裁它）。
bool testInternalVarArgKeepsScratchTailBeforeRealTail() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-scratch-before-real",
                      context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "scratch_before_real_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_scratch_before_real",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *mask =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 524288), "mask");
  llvm::Value *isZero = builder.CreateICmpEQ(
      mask, llvm::ConstantInt::get(i64Type, 0), "mask.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 0),
      llvm::ConstantInt::get(i64Type, 1030), "flags");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rdx, mask, "RDX");
  storeRegister(builder, rcx, llvm::ConstantInt::get(i64Type, 7), "RCX");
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

  caller = module.getFunction("caller_scratch_before_real");
  llvm::Function *callee = module.getFunction("scratch_before_real_callee");
  llvm::CallBase *call =
      caller != nullptr
          ? findCallTo(*caller, "scratch_before_real_callee")
          : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "scratch-before-real callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 4,
               "trailing trim dropped a scratch-like tail before a real tail");
  return ok && verifyOk(
                   module,
                   "module failed verifier after scratch-before-real test");
}

// 反例（open_safer(path, flags, 0600) 形态）：固定 flags 用 select 常量
// 计算，但尾部常量模式 384 (0600) 与 select 分支差异 0x20000 不相等，是
// 真实变参，必须保留。
bool testInternalVarArgKeepsConstantModeVarArg() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-constant-mode", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "constant_mode_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_constant_mode", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *condBit =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 16), "cond.bit");
  llvm::Value *isZero = builder.CreateICmpEQ(
      condBit, llvm::ConstantInt::get(i64Type, 0), "cond.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 592128),
      llvm::ConstantInt::get(i64Type, 723200), "flags");
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rdx,
                llvm::ConstantInt::get(i64Type, 384), "RDX");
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

  caller = module.getFunction("caller_constant_mode");
  llvm::Function *callee = module.getFunction("constant_mode_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "constant_mode_callee") : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "constant-mode callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "real constant mode vararg (0600) was trimmed");
  if (call != nullptr && call->arg_size() == 3) {
    auto *mode = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(2));
    ok &= expect(mode != nullptr && mode->getSExtValue() == 384,
                 "constant mode vararg value changed");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after constant mode vararg test");
}

// 反例（printf("%d %d", x, x) 形态）：两个尾槽携带同一个计算值 x，不能
// 因为 x 参与过中间的 bit 运算就裁掉结尾那份真实变参。
bool testInternalVarArgKeepsDuplicateVarArgValue() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-duplicate", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "duplicate_vararg_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_duplicate_vararg", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *x =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 7), "arg.x");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi,
                llvm::ConstantInt::get(i64Type, 42), "RSI");
  storeRegister(builder, fixture.Rdx, x, "RDX");
  storeRegister(builder, rcx, x, "RCX");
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

  caller = module.getFunction("caller_duplicate_vararg");
  llvm::Function *callee = module.getFunction("duplicate_vararg_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "duplicate_vararg_callee")
                        : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "duplicate-vararg callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 4,
               "duplicate vararg values were trimmed as scratch");
  return ok && verifyOk(
                   module,
                   "module failed verifier after duplicate vararg test");
}

// 反例：显式 callsite hint `vararg_int_args=1` 必须覆盖静态尾部 scratch
// 启发式，保留这个（启发式会裁掉的）尾部槽。
bool testInternalVarArgHintOverridesScratchHeuristic() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-hint-override", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "hint_override_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_hint_override", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *mask =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 524288), "mask");
  llvm::Value *isZero = builder.CreateICmpEQ(
      mask, llvm::ConstantInt::get(i64Type, 0), "mask.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 0),
      llvm::ConstantInt::get(i64Type, 1030), "flags");
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rdx, mask, "RDX");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "caller_hint_override";
  hint.Callee = "hint_override_callee";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.VarArgIntArgs = 1;
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints.push_back(hint);
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints.push_back(hint);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_hint_override");
  llvm::Function *callee = module.getFunction("hint_override_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "hint_override_callee") : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "hint-override callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "vararg_int_args hint was overridden by scratch heuristic");
  return ok && verifyOk(
                   module,
                   "module failed verifier after hint override vararg test");
}

// 反例（B2 provenance）：真实 mode=0600 (384 = 0x180) 恰好等于 select
// 两常量分支 0x40 ^ 0x1c0 的差异位，但 384 没有出现在固定实参计算链的
// 常量操作数中，必须保留为真实变参。
bool testInternalVarArgKeepsUnrelatedConstantMatchingSelectDiff() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-unrelated-select-diff",
                      context);
  InternalVarArgInterfaceFixture fixture = buildInternalVarArgInterfaceFixture(
      module, "unrelated_select_diff_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_unrelated_select_diff",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *condBit =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 16), "cond.bit");
  llvm::Value *isZero = builder.CreateICmpEQ(
      condBit, llvm::ConstantInt::get(i64Type, 0), "cond.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 64),
      llvm::ConstantInt::get(i64Type, 448), "flags");
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rdx,
                llvm::ConstantInt::get(i64Type, 384), "RDX");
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

  caller = module.getFunction("caller_unrelated_select_diff");
  llvm::Function *callee =
      module.getFunction("unrelated_select_diff_callee");
  llvm::CallBase *call =
      caller != nullptr
          ? findCallTo(*caller, "unrelated_select_diff_callee")
          : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "unrelated select-diff callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "real mode=0600 vararg matching select diff without provenance "
               "was trimmed");
  if (call != nullptr && call->arg_size() == 3) {
    auto *mode = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(2));
    ok &= expect(mode != nullptr && mode->getSExtValue() == 384,
                 "mode=0600 vararg value changed");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after unrelated select-diff test");
}

// 反例（B1）：栈槽先存旧值 %w=or(%v,1)，随后被 flags 的 store 覆盖；load
// 只应看到最近一条 store，不能把被覆盖 store 里的 %v 当成固定实参链 scratch。
bool testInternalVarArgKeepsTailFromOverwrittenAllocaStore() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-overwritten-slot", context);
  InternalVarArgInterfaceFixture fixture = buildInternalVarArgInterfaceFixture(
      module, "overwritten_slot_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_overwritten_slot", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "flags.slot");
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *v =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 7), "v");
  llvm::Value *w =
      builder.CreateOr(v, llvm::ConstantInt::get(i64Type, 1), "w");
  llvm::Value *condBit =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 16), "cond.bit");
  llvm::Value *isZero = builder.CreateICmpEQ(
      condBit, llvm::ConstantInt::get(i64Type, 0), "cond.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 0),
      llvm::ConstantInt::get(i64Type, 1030), "flags");
  builder.CreateStore(w, slot);
  builder.CreateStore(flags, slot);
  llvm::Value *loadedFlags = builder.CreateLoad(i64Type, slot, "flags.load");
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, loadedFlags, "RSI");
  storeRegister(builder, fixture.Rdx, v, "RDX");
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

  caller = module.getFunction("caller_overwritten_slot");
  llvm::Function *callee = module.getFunction("overwritten_slot_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "overwritten_slot_callee")
                        : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "overwritten-slot callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "overwritten alloca store made real RDX vararg look like "
               "fixed-argument scratch");
  return ok && verifyOk(
                   module,
                   "module failed verifier after overwritten-slot test");
}

// 反例（B1）：load 在 entry 块，而覆盖同一栈槽的 store 在调用后的另一个块；
// 严格同块到达定值不能跨块收集 store，因此 %v 作为真实尾参必须保留。
bool testInternalVarArgKeepsTailFromCrossBlockAllocaStore() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-cross-block-slot", context);
  InternalVarArgInterfaceFixture fixture = buildInternalVarArgInterfaceFixture(
      module, "cross_block_slot_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_cross_block_slot", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *storeBlock =
      llvm::BasicBlock::Create(context, "store", caller);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", caller);
  llvm::IRBuilder<> entryBuilder(entry);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::AllocaInst *frame =
      entryBuilder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
  entryBuilder.CreateCall(keep, {frame});
  llvm::Value *slot = entryBuilder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "flags.slot");
  llvm::Value *raw =
      loadRegister(entryBuilder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *v =
      entryBuilder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 7), "v");
  llvm::Value *w =
      entryBuilder.CreateOr(v, llvm::ConstantInt::get(i64Type, 1), "w");
  llvm::Value *loaded =
      entryBuilder.CreateLoad(i64Type, slot, "flags.load");
  storeRegister(entryBuilder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(entryBuilder, fixture.Rsi, loaded, "RSI");
  storeRegister(entryBuilder, fixture.Rdx, v, "RDX");
  storeRegister(entryBuilder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  entryBuilder.CreateCall(fixture.Callee,
                          {llvm::ConstantInt::get(i64Type, 0),
                           llvm::ConstantInt::get(i64Type, 0)});
  llvm::Value *branchCond = entryBuilder.CreateICmpEQ(
      raw, llvm::ConstantInt::get(i64Type, 0), "branch.cond");
  entryBuilder.CreateCondBr(branchCond, storeBlock, exit);

  llvm::IRBuilder<> storeBuilder(storeBlock);
  storeBuilder.CreateStore(w, slot);
  storeBuilder.CreateBr(exit);
  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_cross_block_slot");
  llvm::Function *callee = module.getFunction("cross_block_slot_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "cross_block_slot_callee")
                        : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "cross-block-slot callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "cross-block alloca store made real RDX vararg look like "
               "fixed-argument scratch");
  return ok && verifyOk(
                   module,
                   "module failed verifier after cross-block-slot test");
}

// 反例（B3）：shred 形态的 select 分支臂还在另一个调用点被使用，不能在当前
// 调用点把它当 scratch 裁掉。
bool testInternalVarArgKeepsEarlierTailSelectArmUsedByOtherCallsite() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-arm-other-callsite", context);
  InternalVarArgInterfaceFixture fixture = buildInternalVarArgInterfaceFixture(
      module, "arm_other_callsite_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_arm_other_callsite",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *withDirect =
      builder.CreateOr(raw, llvm::ConstantInt::get(i64Type, 16384),
                       "direct.flags");
  llvm::Value *withoutDirect =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 2147467263),
                        "nondirect.flags");
  llvm::Value *cond = builder.CreateICmpEQ(
      raw, llvm::ConstantInt::get(i64Type, 0), "raw.zero");
  llvm::Value *selected =
      builder.CreateSelect(cond, withoutDirect, withDirect, "selected.flags");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi,
                llvm::ConstantInt::get(i64Type, 4), "RSI");
  storeRegister(builder, fixture.Rdx, selected, "RDX");
  storeRegister(builder, rcx, withDirect, "RCX");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi,
                llvm::ConstantInt::get(i64Type, 4), "RSI");
  storeRegister(builder, fixture.Rdx, withDirect, "RDX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_arm_other_callsite");
  llvm::Function *callee =
      module.getFunction("arm_other_callsite_callee");
  std::vector<llvm::CallBase *> calls;
  if (caller != nullptr && callee != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledFunction() == callee) {
        calls.push_back(call);
      }
    }
  }
  bool ok = expect(caller != nullptr && callee != nullptr &&
                       calls.size() == 2,
                   "arm-other-callsite callsites disappeared");
  ok &= expect(!calls.empty() && calls.front()->arg_size() == 4,
               "select arm used by another callsite was trimmed as scratch");
  return ok && verifyOk(
                   module,
                   "module failed verifier after arm-other-callsite test");
}

// 反例（B3）：`foo(fixed, cond ? a : b, b)` 中的普通变量 b（非二元位运算
// 分支臂）不能因为被更早 tail 的 select 引用就裁掉。
bool testInternalVarArgKeepsEarlierTailPlainValueOperand() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-plain-arm", context);
  InternalVarArgInterfaceFixture fixture = buildInternalVarArgInterfaceFixture(
      module, "plain_arm_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_plain_arm", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *condBit =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 16), "cond.bit");
  llvm::Value *cond = builder.CreateICmpEQ(
      condBit, llvm::ConstantInt::get(i64Type, 0), "cond.zero");
  llvm::Value *plainB =
      builder.CreateZExt(cond, i64Type, "plain.b");
  llvm::Value *selected = builder.CreateSelect(
      cond, llvm::ConstantInt::get(i64Type, 1), plainB, "selected");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi,
                llvm::ConstantInt::get(i64Type, 4), "RSI");
  storeRegister(builder, fixture.Rdx, selected, "RDX");
  storeRegister(builder, rcx, plainB, "RCX");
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

  caller = module.getFunction("caller_plain_arm");
  llvm::Function *callee = module.getFunction("plain_arm_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "plain_arm_callee") : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "plain-arm callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 4,
               "ordinary select arm variable was trimmed as scratch");
  return ok && verifyOk(
                   module,
                   "module failed verifier after plain-arm test");
}

// 非阻塞修复：只设置 vararg_float_args 时不应跳过 GP 侧的 scratch 裁剪。
bool testInternalVarArgFloatHintDoesNotDisableGpScratchTrim() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-float-hint", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "float_hint_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_float_hint", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *mask =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 524288), "mask");
  llvm::Value *isZero = builder.CreateICmpEQ(
      mask, llvm::ConstantInt::get(i64Type, 0), "mask.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 0),
      llvm::ConstantInt::get(i64Type, 1030), "flags");
  llvm::GlobalVariable *rcx = module.getGlobalVariable("RCX", true);
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rdx,
                llvm::ConstantInt::get(i64Type, 3), "RDX");
  storeRegister(builder, rcx, mask, "RCX");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "caller_float_hint";
  hint.Callee = "float_hint_callee";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.VarArgFloatArgs = 0;
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints.push_back(hint);
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints.push_back(hint);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module, rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_float_hint");
  llvm::Function *callee = module.getFunction("float_hint_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "float_hint_callee") : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "float-hint callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "vararg_float_args hint disabled GP scratch heuristics");
  if (call != nullptr && call->arg_size() == 3) {
    auto *tail = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(2));
    ok &= expect(tail != nullptr && tail->getSExtValue() == 3,
                 "float-hint GP trim dropped the real RDX vararg");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after float-hint test");
}

// 非阻塞修复：Phase 3 单独运行时没有 Phase 1 的 callsite metadata；
// createReplacementFunctions() 改名后仍必须按原始函数名匹配 hint。
bool testInternalVarArgHintFallbackAfterReplacement() {
  llvm::LLVMContext context;
  llvm::Module module("interface-internal-vararg-hint-fallback", context);
  InternalVarArgInterfaceFixture fixture =
      buildInternalVarArgInterfaceFixture(module, "hint_fallback_callee");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "caller_hint_fallback", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *raw =
      loadRegister(builder, fixture.Rdx, "RDX", "raw.entry");
  llvm::Value *mask =
      builder.CreateAnd(raw, llvm::ConstantInt::get(i64Type, 524288), "mask");
  llvm::Value *isZero = builder.CreateICmpEQ(
      mask, llvm::ConstantInt::get(i64Type, 0), "mask.zero");
  llvm::Value *flags = builder.CreateSelect(
      isZero, llvm::ConstantInt::get(i64Type, 0),
      llvm::ConstantInt::get(i64Type, 1030), "flags");
  storeRegister(builder, fixture.Rdi,
                llvm::ConstantInt::get(i64Type, 4096), "RDI");
  storeRegister(builder, fixture.Rsi, flags, "RSI");
  storeRegister(builder, fixture.Rdx, mask, "RDX");
  storeRegister(builder, fixture.Rax, llvm::ConstantInt::get(i64Type, 0),
                "RAX");
  builder.CreateCall(fixture.Callee,
                     {llvm::ConstantInt::get(i64Type, 0),
                      llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateRetVoid();

  // Phase 1 不带 hint，因此没有 !notdec.callsite_vararg_hint metadata。
  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "caller_hint_fallback";
  hint.Callee = "hint_fallback_callee";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.VarArgIntArgs = 1;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints.push_back(hint);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module, rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  caller = module.getFunction("caller_hint_fallback");
  llvm::Function *callee = module.getFunction("hint_fallback_callee");
  llvm::CallBase *call =
      caller != nullptr ? findCallTo(*caller, "hint_fallback_callee")
                        : nullptr;
  bool ok = expect(caller != nullptr && callee != nullptr && call != nullptr,
                   "hint-fallback callsite disappeared");
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "callsite hint fallback failed after replacement function "
               "rename");
  return ok && verifyOk(
                   module,
                   "module failed verifier after hint fallback test");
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

// 正例：callee 只观察标量 ABI 输入 RSI 的 bit 19（and %esi, 0x80000），
// caller 把自身入口 RSI 传入 callee。修复后稀疏高位需求跨调用点传播，
// callee 与 caller 都必须建出自然宽度 i32 RSI.arg，且调用点正确传参。
bool testSparseHighBitAbiInputParamPropagatesAcrossCall() {
  llvm::LLVMContext context;
  llvm::Module module("interface-sparse-highbit-abi-param", context);
  attachTestAbiWithInputs(module, {"RSI"});
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "sparse_highbit_abi_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "sparse_highbit_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entry = loadRegister(builder, rsi, "RSI", "entry.rsi");
    llvm::Value *entry32 = builder.CreateTrunc(entry, i32, "entry.esi");
    llvm::Value *masked = builder.CreateAnd(
        entry32, llvm::ConstantInt::get(i32, 524288), "esi.bit19");
    builder.CreateStore(masked, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "sparse_highbit_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    (void)loadRegister(builder, rsi, "RSI", "caller.rsi");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("sparse_highbit_callee");
  caller = module.getFunction("sparse_highbit_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "sparse high-bit ABI callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->arg_size() == 1,
               "sparse high-bit RSI callee did not get one parameter");
  if (callee->arg_size() == 1) {
    llvm::Argument *arg = callee->getArg(0);
    ok &= expect(arg->getName() == "RSI.arg",
                 "sparse high-bit callee parameter has the wrong name");
    ok &= expect(arg->getType()->isIntegerTy(32),
                 "sparse high-bit callee parameter is not natural i32");
  }
  ok &= expect(caller->arg_size() == 1,
               "sparse high-bit RSI caller did not propagate its parameter");
  if (caller->arg_size() == 1) {
    llvm::Argument *arg = caller->getArg(0);
    ok &= expect(arg->getName() == "RSI.arg",
                 "sparse high-bit caller parameter has the wrong name");
    ok &= expect(arg->getType()->isIntegerTy(32),
                 "sparse high-bit caller parameter is not natural i32");
  }
  bool sawCalleeCall = false;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr || call->getCalledFunction() != callee) {
      continue;
    }
    sawCalleeCall = true;
    ok &= expect(call->arg_size() == 1,
                 "sparse high-bit callee callsite dropped the RSI argument");
    if (call->arg_size() == 1) {
      llvm::Value *passed = call->getArgOperand(0);
      ok &= expect(!llvm::isa<llvm::ConstantInt>(passed),
                   "sparse high-bit callee callsite materialized the RSI "
                   "argument as a constant");
      if (caller->arg_size() == 1) {
        ok &= expect(passed == caller->getArg(0),
                     "sparse high-bit callee callsite did not pass the "
                     "caller RSI parameter");
      }
    }
  }
  ok &= expect(sawCalleeCall, "sparse high-bit callee call is missing");
  ok &= expect(!hasRegisterLoad(*callee, "RSI"),
               "sparse high-bit callee left an RSI register read");
  ok &= expect(!hasRegisterLoad(*caller, "RSI"),
               "sparse high-bit caller left an RSI register read");
  return ok &&
         verifyOk(module,
                  "module failed verifier after sparse high-bit ABI param test");
}

// 负例：非 ABI 输入寄存器 R12 的入口中段读 [8:32) 必须继续被 !hasLowBit
// 门控拦住：不能把 R12 传播成 caller 形参，也不能在 callee 建出 R12 形参。
bool testMidRegisterNonAbiInputR12ParamBlocked() {
  llvm::LLVMContext context;
  llvm::Module module("interface-r12-mid-non-abi-param", context);
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "r12_mid_interface_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, r12->getType(), i8, 64, 8);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, r12->getType(), i32, 64, 32);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "r12_mid_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateCall(partialWrite,
                       {r12, llvm::ConstantInt::get(i8, 7),
                        llvm::ConstantInt::get(i64, 0)});
    llvm::Value *midValue =
        builder.CreateCall(partialRead, {r12, llvm::ConstantInt::get(i64, 0)},
                           "entry.r12.eax");
    builder.CreateStore(midValue, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "r12_mid_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    (void)loadRegister(builder, r12, "R12", "caller.r12");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("r12_mid_callee");
  caller = module.getFunction("r12_mid_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "R12 mid-register callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  for (const llvm::Argument &arg : callee->args()) {
    ok &= expect(!arg.getName().starts_with("R12"),
                 "R12 mid-register read created a callee parameter");
  }
  for (const llvm::Argument &arg : caller->args()) {
    ok &= expect(!arg.getName().starts_with("R12"),
                 "R12 mid-register demand propagated into a caller parameter");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after R12 mid-register interface test");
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
    // RAX 在调用后被 store 观察，属于真正被观察的 clobber：已知 void 外部
    // 函数不能提供返回槽，必须继续保留寄存器读。
    ok &= expect(hasRegisterLoad(*caller, "RAX"),
                 "observed RAX clobber_read was dropped for _ZdlPv");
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

// 外部返回槽多数投票测试用 ABI：一个整型输出 RAX 与一个浮点输出
// XMM0_Qa（映射到 ZMM0 单元），以及一个整型入参 RDI。
void attachIntFloatExternalReturnTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__int_float_external_return_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "RDI";
  abi.Inputs.push_back(input);

  auto addOutput = [&](const char *name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = isFloat ? 4 : 1;
    output.MaxSize = 8;
    if (isFloat) {
      output.MetaType = "float";
    }
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);

    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  };
  addOutput("RAX", false);
  addOutput("XMM0_Qa", true);
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 多调用点外部声明的返回槽：observations 每项 bit0 表示该调用点观察
// RAX，bit1 表示观察 ZMM0。多调用点且两者都被观察时，按 callsite 计数
// 多数决定整型（i64）或浮点（double）返回；单调用点保持原优先级（浮点）。
bool runObservedExternalReturnMajorityCase(
    const char *moduleName, const char *externalName,
    const std::vector<unsigned> &observations, bool expectInteger) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachIntFloatExternalReturnTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "RSP");
  auto *intSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      std::string(moduleName) + ".int.sink");
  auto *floatSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      std::string(moduleName) + ".float.sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, externalName, module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      std::string(moduleName) + ".caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead64 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, zmm->getType(), i64Type, 512, 64);
  for (unsigned index = 0; index < observations.size(); ++index) {
    storeRegister(builder, rdi,
                  llvm::ConstantInt::get(i64Type, index + 1), "RDI");
    builder.CreateCall(external);
    if ((observations[index] & 1u) != 0) {
      llvm::Value *returned = loadRegister(builder, rax, "RAX", "ret.rax");
      builder.CreateStore(returned, intSink);
    }
    if ((observations[index] & 2u) != 0) {
      llvm::Value *returned = builder.CreateCall(
          partialRead64, {zmm, llvm::ConstantInt::get(i64Type, 0)},
          "ret.zmm0");
      builder.CreateStore(returned, floatSink);
    }
  }
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  external = module.getFunction(externalName);
  bool ok = expect(external != nullptr,
                   "majority-vote external declaration is missing");
  if (external != nullptr) {
    if (expectInteger) {
      ok &= expect(external->getReturnType()->isIntegerTy(64),
                   "majority integer external did not return i64 (RAX)");
    } else {
      ok &= expect(external->getReturnType()->isDoubleTy(),
                   "majority float external did not return double (ZMM0)");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after external return "
                        "majority-vote test");
}

// 3 个调用点观察 RAX、1 个观察 ZMM0：整型返回胜出，声明返回 i64。
bool testMultiCallsiteExternalReturnIntegerMajority() {
  return runObservedExternalReturnMajorityCase(
      "interface-external-return-int-majority",
      "multi_site_int_majority_external", {1u, 1u, 1u, 2u},
      /*expectInteger=*/true);
}

// 3 个调用点观察 ZMM0、1 个观察 RAX：浮点返回胜出，声明返回 double。
bool testMultiCallsiteExternalReturnFloatMajority() {
  return runObservedExternalReturnMajorityCase(
      "interface-external-return-float-majority",
      "multi_site_float_majority_external", {2u, 2u, 2u, 1u},
      /*expectInteger=*/false);
}

// 单调用点同时观察 RAX 和 ZMM0：保持原有浮点优先行为（double）。
bool testSingleCallsiteExternalReturnKeepsFloatPriority() {
  return runObservedExternalReturnMajorityCase(
      "interface-external-return-single-both",
      "single_site_both_observed_external", {3u},
      /*expectInteger=*/false);
}

// FFmpeg / libva / libstdc++ 关键外部原型：多返回槽 pair、i32 返回、
// void 返回以及指针返回都必须按真实导入签名钉死。
bool testFfmpegLibvaAndRehashPrototypes() {
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  struct ExpectedPrototype {
    const char *Name;
    unsigned FixedArgs;
    unsigned MaxReturnRegisters;
    std::optional<ValueType> TypedReturn;
  };
  const ExpectedPrototype expected[] = {
      {"_ZNKSt8__detail20_Prime_rehash_policy14_M_need_rehashEmmm", 4, 2,
       std::nullopt},
      {"vaMapBuffer", 3, 1, ValueType::I32},
      {"av_freep", 1, 0, std::nullopt},
      {"av_frame_free", 1, 0, std::nullopt},
      {"av_calloc", 2, 1, ValueType::PointerSized},
      {"av_mallocz", 1, 1, ValueType::PointerSized},
      {"av_frame_alloc", 0, 1, ValueType::PointerSized},
      {"av_pix_fmt_desc_get", 1, 1, ValueType::PointerSized},
      {"av_buffer_pool_get", 1, 1, ValueType::PointerSized},
      {"av_buffer_pool_init", 2, 1, ValueType::PointerSized},
  };
  bool ok = true;
  for (const ExpectedPrototype &prototype : expected) {
    auto it = prototypes.find(prototype.Name);
    ok &= expect(it != prototypes.end(),
                 (std::string("missing external prototype for ") +
                  prototype.Name)
                     .c_str());
    if (it == prototypes.end()) {
      continue;
    }
    const notdec::bin2llvm::NativeExternalPrototype &actual = it->second;
    ok &= expect(actual.FixedArgs == prototype.FixedArgs &&
                     !actual.VarArg && !actual.NoReturn &&
                     actual.MaxReturnRegisters ==
                         prototype.MaxReturnRegisters &&
                     actual.TypedReturn == prototype.TypedReturn,
                 (std::string("external prototype signature mismatch for ") +
                  prototype.Name)
                     .c_str());
  }
  auto rehashIt =
      prototypes.find("_ZNKSt8__detail20_Prime_rehash_policy14_M_need_rehashEmmm");
  ok &= expect(rehashIt != prototypes.end(),
               "Prime_rehash_policy::_M_need_rehash prototype is missing");
  if (rehashIt != prototypes.end()) {
    const notdec::bin2llvm::NativeExternalPrototype &actual = rehashIt->second;
    ok &= expect(actual.TypedParams ==
                     std::vector<ValueType>{ValueType::I64, ValueType::I64,
                                            ValueType::I64, ValueType::I64},
                 "Prime_rehash_policy::_M_need_rehash params are not 4x i64");
    ok &= expect(actual.ReturnSlots.size() == 2 &&
                     actual.ReturnSlots[0].Register == "RAX" &&
                     actual.ReturnSlots[1].Register == "RDX",
                 "Prime_rehash_policy::_M_need_rehash did not keep RAX+RDX "
                 "return slots");
  }
  auto freepIt = prototypes.find("av_freep");
  ok &= expect(freepIt != prototypes.end() &&
                   freepIt->second.ReturnSlots.empty(),
               "av_freep unexpectedly gained explicit return slots");
  return ok;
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

// <stdio_ext.h> 的 __fpurge 是 1 参 void：缺失原型时未知外部函数按 0 参
// 处理，透传的 FILE* 实参会被静默丢掉；<fcntl.h> 的 posix_fadvise 是
// 4 参返回 int：缺失时尾调用的第 4 参（advice）会被丢成常量 0。
// 同批补齐的 __fpending/__fbufsize 等原型须保持各自固定的参数/返回值数。
bool testStdioExtAndPosixFadvisePrototypes() {
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  struct ExpectedPrototype {
    const char *Name;
    unsigned FixedArgs;
    unsigned MaxReturnRegisters;
    std::optional<ValueType> TypedReturn;
  };
  const ExpectedPrototype expected[] = {
      {"__fpurge", 1, 0, std::nullopt},
      {"__fpending", 1, 1, ValueType::PointerSized},
      {"__fbufsize", 1, 1, ValueType::PointerSized},
      {"__flbf", 1, 1, ValueType::I32},
      {"__freadable", 1, 1, ValueType::I32},
      {"__fwritable", 1, 1, ValueType::I32},
      {"__freading", 1, 1, ValueType::I32},
      {"__fwriting", 1, 1, ValueType::I32},
      {"posix_fadvise", 4, 1, ValueType::I32},
      {"posix_fadvise64", 4, 1, ValueType::I32},
      {"posix_fallocate", 3, 1, ValueType::I32},
      {"posix_fallocate64", 3, 1, ValueType::I32},
  };
  bool ok = true;
  for (const ExpectedPrototype &prototype : expected) {
    auto it = prototypes.find(prototype.Name);
    ok &= expect(it != prototypes.end(),
                 (std::string("missing external prototype for ") +
                  prototype.Name)
                     .c_str());
    ok &= expect(it != prototypes.end() &&
                     it->second.FixedArgs == prototype.FixedArgs &&
                     !it->second.VarArg && !it->second.NoReturn &&
                     it->second.MaxReturnRegisters ==
                         prototype.MaxReturnRegisters &&
                     it->second.TypedReturn == prototype.TypedReturn,
                 (std::string("external prototype signature mismatch for ") +
                  prototype.Name)
                     .c_str());
  }
  return ok;
}

// POSIX/glibc batch2（logs/20261213-05）：copy_file_range 是 6 参而
// aligned_alloc 是 2 参，缺失原型时未知外部函数按 0 参处理会静默丢掉
// 全部实参（O2/cat 的 rpl_copy_file_range/xalignalloc 即如此）；*_unlocked
// 系列与 mkstemp/linkat/tolower 等同理。签名按系统头文件核对，逐项钉死
// FixedArgs 与 TypedReturn，clearerr_unlocked 为 void 不留返回槽。
bool testPosixBatch2ExternalPrototypes() {
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  struct ExpectedPrototype {
    const char *Name;
    unsigned FixedArgs;
    unsigned MaxReturnRegisters;
    std::optional<ValueType> TypedReturn;
  };
  const ExpectedPrototype expected[] = {
      {"aligned_alloc", 2, 1, ValueType::PointerSized},
      {"bcmp", 3, 1, ValueType::I32},
      {"clearerr_unlocked", 1, 0, std::nullopt},
      {"copy_file_range", 6, 1, ValueType::PointerSized},
      {"fchdir", 1, 1, ValueType::I32},
      {"fdopendir", 1, 1, ValueType::PointerSized},
      {"feof", 1, 1, ValueType::I32},
      {"feof_unlocked", 1, 1, ValueType::I32},
      {"ferror", 1, 1, ValueType::I32},
      {"ferror_unlocked", 1, 1, ValueType::I32},
      {"fflush_unlocked", 1, 1, ValueType::I32},
      {"fread_unlocked", 4, 1, ValueType::PointerSized},
      {"fwrite_unlocked", 4, 1, ValueType::PointerSized},
      {"getc_unlocked", 1, 1, ValueType::I32},
      {"linkat", 5, 1, ValueType::I32},
      {"mkfifo", 2, 1, ValueType::I32},
      {"mknod", 3, 1, ValueType::I32},
      {"mkostemp", 2, 1, ValueType::I32},
      {"mkstemp", 1, 1, ValueType::I32},
      {"putchar_unlocked", 1, 1, ValueType::I32},
      {"reallocarray", 3, 1, ValueType::PointerSized},
      {"symlinkat", 3, 1, ValueType::I32},
      {"tolower", 1, 1, ValueType::I32},
      {"toupper", 1, 1, ValueType::I32},
  };
  bool ok = true;
  for (const ExpectedPrototype &prototype : expected) {
    auto it = prototypes.find(prototype.Name);
    ok &= expect(it != prototypes.end(),
                 (std::string("missing external prototype for ") +
                  prototype.Name)
                     .c_str());
    ok &= expect(it != prototypes.end() &&
                     it->second.FixedArgs == prototype.FixedArgs &&
                     !it->second.VarArg && !it->second.NoReturn &&
                     it->second.MaxReturnRegisters ==
                         prototype.MaxReturnRegisters &&
                     it->second.TypedReturn == prototype.TypedReturn,
                 (std::string("external prototype signature mismatch for ") +
                  prototype.Name)
                     .c_str());
  }
  return ok;
}

// 高频标准 C/POSIX 库函数按真实签名钉死返回类型，防止个别调用点的偶发
// XMM 观察把 void 或整型/指针返回值污染成 double。
bool testHighFrequencyCLibraryPrototypes() {
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  struct ExpectedPrototype {
    const char *Name;
    unsigned FixedArgs;
    bool VarArg;
    unsigned MaxReturnRegisters;
    std::optional<ValueType> TypedReturn;
  };
  const ExpectedPrototype expected[] = {
      {"free", 1, false, 0, std::nullopt},
      {"qsort", 4, false, 0, std::nullopt},
      {"perror", 1, false, 0, std::nullopt},
      {"rewind", 1, false, 0, std::nullopt},
      {"dcgettext", 3, false, 1, ValueType::PointerSized},
      {"strlen", 1, false, 1, ValueType::PointerSized},
      {"memcpy", 3, false, 1, ValueType::PointerSized},
      {"memmove", 3, false, 1, ValueType::PointerSized},
      {"memset", 3, false, 1, ValueType::PointerSized},
      {"memchr", 3, false, 1, ValueType::PointerSized},
      {"strchr", 2, false, 1, ValueType::PointerSized},
      {"strstr", 2, false, 1, ValueType::PointerSized},
      {"strcpy", 2, false, 1, ValueType::PointerSized},
      {"strncpy", 3, false, 1, ValueType::PointerSized},
      {"strcat", 2, false, 1, ValueType::PointerSized},
      {"strtol", 3, false, 1, ValueType::PointerSized},
      {"malloc", 1, false, 1, ValueType::PointerSized},
      {"calloc", 2, false, 1, ValueType::PointerSized},
      {"realloc", 2, false, 1, ValueType::PointerSized},
      {"fopen", 2, false, 1, ValueType::PointerSized},
      {"getenv", 1, false, 1, ValueType::PointerSized},
      {"strcmp", 2, false, 1, ValueType::I32},
      {"strncmp", 3, false, 1, ValueType::I32},
      {"strcasecmp", 2, false, 1, ValueType::I32},
      {"strncasecmp", 3, false, 1, ValueType::I32},
      {"strcoll", 2, false, 1, ValueType::I32},
      {"fclose", 1, false, 1, ValueType::I32},
      {"putc", 2, false, 1, ValueType::I32},
      {"fputc", 2, false, 1, ValueType::I32},
      {"getc", 1, false, 1, ValueType::I32},
      {"fgetc", 1, false, 1, ValueType::I32},
      {"fprintf", 2, true, 1, ValueType::I32},
      {"printf", 1, true, 1, ValueType::I32},
      {"sprintf", 2, true, 1, ValueType::I32},
      {"__sprintf_chk", 4, true, 1, ValueType::I32},
      {"sigismember", 2, false, 1, ValueType::I32},
  };
  bool ok = true;
  for (const ExpectedPrototype &prototype : expected) {
    auto it = prototypes.find(prototype.Name);
    ok &= expect(it != prototypes.end(),
                 (std::string("missing external prototype for ") +
                  prototype.Name)
                     .c_str());
    if (it == prototypes.end()) {
      continue;
    }
    const notdec::bin2llvm::NativeExternalPrototype &actual = it->second;
    ok &= expect(actual.FixedArgs == prototype.FixedArgs &&
                     actual.VarArg == prototype.VarArg &&
                     !actual.NoReturn &&
                     actual.MaxReturnRegisters ==
                         prototype.MaxReturnRegisters &&
                     actual.TypedReturn == prototype.TypedReturn,
                 (std::string("external prototype signature mismatch for ") +
                  prototype.Name)
                     .c_str());
  }
  return ok;
}

// MSVC UCRT / Win32 (Kernel32) 常见导入函数原型。UCRT 的 __stdio_common_*
// 是含 va_list 形参的普通非变参函数；void 原型必须保持零返回槽，terminate
// 必须是 noreturn。逐项钉死 FixedArgs / VarArg / NoReturn / 返回属性。
bool testMsvcUcrtAndWin32Prototypes() {
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  const notdec::bin2llvm::NativeExternalPrototypeMap &prototypes =
      notdec::bin2llvm::defaultNativeExternalPrototypes();
  struct ExpectedPrototype {
    const char *Name;
    unsigned FixedArgs;
    unsigned MaxReturnRegisters;
    std::optional<ValueType> TypedReturn;
    bool NoReturn;
  };
  const ExpectedPrototype expected[] = {
      // UCRT stdio / startup / runtime.
      {"__stdio_common_vfprintf", 5, 1, ValueType::I32, false},
      {"__stdio_common_vsprintf", 6, 1, ValueType::I32, false},
      {"__stdio_common_vsnprintf_s", 7, 1, ValueType::I32, false},
      {"__acrt_iob_func", 1, 1, ValueType::PointerSized, false},
      {"_initterm", 2, 0, std::nullopt, false},
      {"_initterm_e", 2, 1, ValueType::I32, false},
      {"_set_new_mode", 1, 1, ValueType::I32, false},
      {"_configthreadlocale", 1, 1, ValueType::I32, false},
      {"__setusermatherr", 1, 0, std::nullopt, false},
      {"_set_app_type", 1, 0, std::nullopt, false},
      {"_set_fmode", 1, 1, ValueType::I32, false},
      {"__p___argc", 0, 1, ValueType::PointerSized, false},
      {"__p___argv", 0, 1, ValueType::PointerSized, false},
      {"__p__commode", 0, 1, ValueType::PointerSized, false},
      {"_get_initial_narrow_environment", 0, 1, ValueType::PointerSized,
       false},
      {"_initialize_narrow_environment", 0, 1, ValueType::I32, false},
      {"_configure_narrow_argv", 1, 1, ValueType::I32, false},
      {"_cexit", 0, 0, std::nullopt, false},
      {"_c_exit", 0, 0, std::nullopt, false},
      {"_initialize_onexit_table", 1, 1, ValueType::I32, false},
      {"_register_onexit_function", 2, 1, ValueType::I32, false},
      {"_crt_atexit", 1, 1, ValueType::I32, false},
      {"_register_thread_local_exe_atexit_callback", 1, 0, std::nullopt,
       false},
      {"_seh_filter_exe", 2, 1, ValueType::I32, false},
      {"__current_exception", 0, 1, ValueType::PointerSized, false},
      {"__current_exception_context", 0, 1, ValueType::PointerSized, false},
      {"terminate", 0, 0, std::nullopt, true},
      {"__std_type_info_destroy_list", 1, 0, std::nullopt, false},
      // Win32 Kernel32.
      {"GetSystemTimeAsFileTime", 1, 0, std::nullopt, false},
      {"QueryPerformanceCounter", 1, 1, ValueType::I32, false},
      {"GetCurrentProcessId", 0, 1, ValueType::I32, false},
      {"GetCurrentThreadId", 0, 1, ValueType::I32, false},
      {"IsDebuggerPresent", 0, 1, ValueType::I32, false},
      {"IsProcessorFeaturePresent", 1, 1, ValueType::I32, false},
      {"GetModuleHandleW", 1, 1, ValueType::PointerSized, false},
      {"GetStartupInfoW", 1, 0, std::nullopt, false},
      {"InitializeSListHead", 1, 0, std::nullopt, false},
      {"RtlCaptureContext", 1, 0, std::nullopt, false},
      {"RtlLookupFunctionEntry", 3, 1, ValueType::PointerSized, false},
      {"RtlVirtualUnwind", 8, 1, ValueType::PointerSized, false},
      {"UnhandledExceptionFilter", 1, 1, ValueType::I32, false},
      {"SetUnhandledExceptionFilter", 1, 1, ValueType::PointerSized, false},
  };
  bool ok = true;
  for (const ExpectedPrototype &prototype : expected) {
    auto it = prototypes.find(prototype.Name);
    const bool found = it != prototypes.end();
    ok &= expect(found,
                 (std::string("missing external prototype for ") +
                  prototype.Name)
                     .c_str());
    if (!found) {
      continue;
    }
    const notdec::bin2llvm::NativeExternalPrototype &actual = it->second;
    ok &= expect(actual.FixedArgs == prototype.FixedArgs &&
                     actual.TypedParams.size() == prototype.FixedArgs &&
                     !actual.VarArg &&
                     actual.NoReturn == prototype.NoReturn &&
                     actual.MaxReturnRegisters ==
                         prototype.MaxReturnRegisters &&
                     actual.TypedReturn == prototype.TypedReturn,
                 (std::string("external prototype signature mismatch for ") +
                  prototype.Name)
                     .c_str());
  }
  auto vfprintfIt = prototypes.find("__stdio_common_vfprintf");
  ok &= expect(
      vfprintfIt != prototypes.end() &&
          vfprintfIt->second.TypedParams ==
              std::vector<ValueType>{ValueType::I64,
                                     ValueType::PointerSized,
                                     ValueType::PointerSized,
                                     ValueType::PointerSized,
                                     ValueType::PointerSized},
      "__stdio_common_vfprintf typed parameters do not match the UCRT "
      "signature");
  return ok;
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

// 0 参已知外部原型且没有显式 TypedReturn（getpagesize/getuid/rand/...）：
// 调用点观察到的 RAX 低 32 位必须补成返回槽，声明从 void() 变成 i64()，
// 调用点拿到返回值；不能退化回 RAX.clobber_read。
bool testZeroArgKnownExternalObservedReturnMaterialized() {
  llvm::LLVMContext context;
  llvm::Module module("interface-zeroarg-known-return", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "getpagesize_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *getpagesize = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "getpagesize", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_getpagesize", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(getpagesize);
  llvm::Value *wide = loadRegister(builder, rax, "RAX", "getpagesize.ret");
  llvm::Value *low = builder.CreateTrunc(wide, i32Type, "getpagesize.low");
  builder.CreateStore(low, sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  getpagesize = module.getFunction("getpagesize");
  caller = module.getFunction("call_getpagesize");
  ok &= expect(getpagesize != nullptr && caller != nullptr,
               "getpagesize declaration/caller is missing");
  if (getpagesize != nullptr) {
    ok &= expect(getpagesize->getReturnType()->isIntegerTy(64),
                 "zero-arg known external return was not materialized");
    ok &= expect(getpagesize->arg_size() == 0 &&
                     !getpagesize->getFunctionType()->isVarArg(),
                 "zero-arg known external grew parameters");
  }
  if (caller != nullptr) {
    llvm::CallBase *call = findCallTo(*caller, "getpagesize");
    ok &= expect(call != nullptr, "getpagesize call disappeared");
    ok &= expect(call != nullptr && call->getType()->isIntegerTy(64),
                 "getpagesize call site did not receive the return value");
  }
  ok &= expect(countLoadsOfGlobal(module, rax) == 0,
               "zero-arg known external left an RAX clobber read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after zero-arg return test");
}

// 0 参且显式 MaxReturnRegisters=0 的 void 外部原型：即使调用点观察了 RAX，
// 也不得补出返回值（声明与调用点都保持 void）。
bool testZeroArgKnownVoidExternalObservedReturnStaysVoid() {
  llvm::LLVMContext context;
  llvm::Module module("interface-zeroarg-known-void", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "zeroarg_void_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "zeroarg_void_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_zeroarg_void", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(external);
  builder.CreateStore(loadRegister(builder, rax, "RAX", "zeroarg_void.ret"),
                      sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions options;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.FixedArgs = 0;
  prototype.MaxReturnRegisters = 0;
  options.ExternalPrototypes.emplace("zeroarg_void_ext", prototype);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module, options);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  external = module.getFunction("zeroarg_void_ext");
  caller = module.getFunction("call_zeroarg_void");
  ok &= expect(external != nullptr && caller != nullptr,
               "zeroarg void external/caller is missing");
  if (external != nullptr) {
    ok &= expect(external->getReturnType()->isVoidTy(),
                 "explicit void zero-arg external gained a return value");
  }
  if (caller != nullptr) {
    llvm::CallBase *call = findCallTo(*caller, "zeroarg_void_ext");
    ok &= expect(call != nullptr && call->getType()->isVoidTy(),
                 "explicit void zeroarg call site gained a return value");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after zeroarg void return test");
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
  i8Pin.Params.emplace();
  i8Pin.Params->push_back(notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  i8Pin.Returns.emplace();
  i8Pin.Returns->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RAX", 8});
  notdec::bin2llvm::NativeSignaturePin voidPin;
  voidPin.Params.emplace();
  voidPin.Params->push_back(notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  voidPin.Returns.emplace();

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

// 部分覆盖（仅 returns: []）：根函数仍自动推断 6 个寄存器形参与
// stack+8/stack+16 栈形参前缀，返回类型钉成 void，且不残留 @RSP/@RAX 读。
bool testPartialPinnedReturnsPreservesMultiStackParamsRoot() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-returns-root", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  const char *integerNames[] = {"RDI", "RSI", "RDX", "RCX", "R8", "R9"};
  for (const char *name : integerNames) {
    (void)createRegisterGlobal(module, name);
  }
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_multi_stack_root_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_returns_multi_stack_root", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::Value *combined = nullptr;
    for (const char *name : integerNames) {
      llvm::GlobalVariable *reg = module.getGlobalVariable(name);
      llvm::Value *loaded =
          loadRegister(builder, reg, name, std::string(name) + ".value");
      combined = combined == nullptr
                     ? loaded
                     : builder.CreateOr(combined, loaded,
                                        std::string(name) + ".combined");
    }
    llvm::Value *spValue =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    for (uint64_t offset : {8ULL, 16ULL}) {
      llvm::Value *address = builder.CreateAdd(
          spValue, llvm::ConstantInt::get(i64Type, offset),
          "stack." + llvm::Twine(offset) + ".address");
      llvm::Value *loaded = builder.CreateLoad(
          i64Type, builder.CreateIntToPtr(address, ptrType),
          "stack." + llvm::Twine(offset) + ".load");
      combined = builder.CreateOr(combined, loaded,
                                  "stack." + llvm::Twine(offset) + ".combined");
    }
    builder.CreateStore(combined, sink);
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 7), "RAX");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Returns.emplace();
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["partial_returns_multi_stack_root"] = pin;
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial returns root left boundary nodes");
  root = module.getFunction("partial_returns_multi_stack_root");
  ok &= expect(root != nullptr, "partial returns root is missing");
  if (root != nullptr) {
    ok &= expect(root->getReturnType()->isVoidTy(),
                 "partial returns root was not rewritten to void");
    ok &= expect(root->arg_size() == 8,
                 "partial returns root did not keep 6 register + 2 stack "
                 "params");
    if (root->arg_size() == 8) {
      for (size_t index = 0; index < 6; ++index) {
        llvm::Argument &arg = *root->getArg(index);
        std::string expected =
            std::string(integerNames[index]) + ".arg";
        ok &= expect(arg.getType()->isIntegerTy(64) &&
                         arg.getName() == expected,
                     "partial returns root lost or reordered register param");
      }
      ok &= expect(root->getArg(6)->getType()->isIntegerTy(64) &&
                       root->getArg(6)->getName() == "stack+8.arg" &&
                       root->getArg(7)->getType()->isIntegerTy(64) &&
                       root->getArg(7)->getName() == "stack+16.arg",
                   "partial returns root lost or reordered stack params");
    }
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "partial returns root kept a residual @RSP read");
  ok &= expect(countLoadsOfGlobal(module, rax) == 0,
               "partial returns root kept a residual @RAX read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial returns root test");
}

// 部分覆盖（仅 returns: []）的内部 callee：appendInternalStackParams 收集的
// 寄存器形参与 stack+8/stack+16 前缀必须保留，并通过 refineInternalStackParams
// 精化后与 caller 调用点对齐。
bool testPartialPinnedReturnsPreservesMultiStackParamsCallee() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-returns-callee", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  const char *integerNames[] = {"RDI", "RSI", "RDX", "RCX", "R8", "R9"};
  for (const char *name : integerNames) {
    (void)createRegisterGlobal(module, name);
  }
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_multi_stack_callee_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_returns_multi_stack_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *combined = nullptr;
    for (const char *name : integerNames) {
      llvm::GlobalVariable *reg = module.getGlobalVariable(name);
      llvm::Value *loaded =
          loadRegister(builder, reg, name, std::string(name) + ".value");
      combined = combined == nullptr
                     ? loaded
                     : builder.CreateOr(combined, loaded,
                                        std::string(name) + ".combined");
    }
    llvm::Value *spValue =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    for (uint64_t offset : {8ULL, 16ULL}) {
      llvm::Value *address = builder.CreateAdd(
          spValue, llvm::ConstantInt::get(i64Type, offset),
          "stack." + llvm::Twine(offset) + ".address");
      llvm::Value *loaded = builder.CreateLoad(
          i64Type, builder.CreateIntToPtr(address, ptrType),
          "stack." + llvm::Twine(offset) + ".load");
      combined = builder.CreateOr(combined, loaded,
                                  "stack." + llvm::Twine(offset) + ".combined");
    }
    builder.CreateStore(combined, sink);
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 9), "RAX");
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_returns_multi_stack_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *spValue =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *adjusted = builder.CreateSub(
        spValue, llvm::ConstantInt::get(i64Type, 32), "RSP.adjust");
    storeRegister(builder, rsp, adjusted, "RSP");
    for (size_t index = 0; index < 6; ++index) {
      llvm::GlobalVariable *reg =
          module.getGlobalVariable(integerNames[index]);
      storeRegister(builder, reg,
                    llvm::ConstantInt::get(i64Type, 0x10 + index),
                    integerNames[index]);
    }
    for (unsigned index = 0; index < 2; ++index) {
      llvm::Value *slot = builder.CreateInBoundsGEP(
          i8Type, frame,
          llvm::ConstantInt::get(i64Type, index * 8),
          "outgoing.slot." + llvm::Twine(index));
      builder.CreateStore(
          llvm::ConstantInt::get(i64Type, 0x100 + index), slot);
    }
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Returns.emplace();
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["partial_returns_multi_stack_callee"] = pin;
  demandOptions.PinnedSignatures["partial_returns_multi_stack_caller"] = pin;
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial returns callee left boundary nodes");
  callee = module.getFunction("partial_returns_multi_stack_callee");
  caller = module.getFunction("partial_returns_multi_stack_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "partial returns callee/caller missing");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isVoidTy(),
                 "partial returns callee was not rewritten to void");
    ok &= expect(callee->arg_size() == 8,
                 "partial returns callee did not keep 6 register + 2 stack "
                 "params");
    if (callee->arg_size() == 8) {
      for (size_t index = 0; index < 6; ++index) {
        llvm::Argument &arg = *callee->getArg(index);
        std::string expected =
            std::string(integerNames[index]) + ".arg";
        ok &= expect(arg.getType()->isIntegerTy(64) &&
                         arg.getName() == expected,
                     "partial returns callee lost or reordered register param");
      }
      ok &= expect(callee->getArg(6)->getName() == "stack+8.arg" &&
                       callee->getArg(7)->getName() == "stack+16.arg",
                   "partial returns callee lost or reordered stack params");
    }
    ok &= expect(!functionHasRegisterRead(*callee, rax),
                 "partial returns callee kept a residual @RAX read");
  }
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "partial_returns_multi_stack_callee");
    ok &= expect(call != nullptr && call->arg_size() == 8,
                 "partial returns caller did not pass all 8 arguments");
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "partial returns callee test kept a residual @RSP read");
  ok &= expect(countLoadsOfGlobal(module, rax) == 0,
               "partial returns callee test kept a residual @RAX read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial returns callee test");
}

// 部分覆盖（仅 params: ["RDI"]）：无调用者根函数仍自动保留 ABI 返回值。
bool testPartialPinnedParamsOnlyKeepsAutoReturn() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-params-auto-return", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_params_auto_return_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_params_auto_return_root", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::Value *arg =
        loadRegister(builder, rdi, "RDI", "partial.params.arg");
    builder.CreateStore(arg, sink);
    storeRegister(builder, rax,
                  llvm::ConstantInt::get(
                      llvm::Type::getInt64Ty(context), 11),
                  "RAX");
    builder.CreateRetVoid();
  }
  llvm::Function *i32Root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_params_auto_return_i32_root", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", i32Root));
    llvm::Value *arg =
        loadRegister(builder, rdi, "RDI", "partial.params.i32.arg");
    builder.CreateStore(arg, sink);
    llvm::Value *low = builder.CreateTrunc(
        arg, llvm::Type::getInt32Ty(context), "partial.params.i32.low");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        llvm::Type::getInt32Ty(context), 32, 0, low,
        "partial.params.i32.return");
    builder.CreateRetVoid();
  }
  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Params.emplace();
  pin.Params->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["partial_params_auto_return_root"] = pin;
  demandOptions.PinnedSignatures["partial_params_auto_return_i32_root"] =
      pin;
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial params root left boundary nodes");
  root = module.getFunction("partial_params_auto_return_root");
  i32Root = module.getFunction("partial_params_auto_return_i32_root");
  ok &= expect(root != nullptr && i32Root != nullptr,
               "partial params roots are missing");
  if (root != nullptr) {
    ok &= expect(root->getReturnType()->isIntegerTy(64),
                 "params-only pin suppressed the auto-inferred i64 return");
    ok &= expect(root->arg_size() == 1 &&
                     root->getArg(0)->getType()->isIntegerTy(64) &&
                     root->getArg(0)->getName() == "RDI.arg",
                 "params-only pin did not keep the pinned RDI parameter");
  }
  if (i32Root != nullptr) {
    ok &= expect(i32Root->getReturnType()->isIntegerTy(32),
                 "params-only pin suppressed the auto-inferred i32 return");
    ok &= expect(i32Root->arg_size() == 1 &&
                     i32Root->getArg(0)->getType()->isIntegerTy(64) &&
                     i32Root->getArg(0)->getName() == "RDI.arg",
                 "params-only i32 root did not keep the pinned RDI parameter");
  }
  ok &= expect(countLoadsOfGlobal(module, rax) == 0,
               "params-only auto return kept a residual @RAX read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial params auto return");
}

// 部分覆盖（仅 returns: []）的 void callee 被 caller 调用并读取 RAX：不得
// 反灌 LiveOut[RAX] 或长出 RAX 形参，caller 保留边界寄存器读。
bool testPartialPinnedVoidCalleeBlocksReturnLeakEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-void-callee-leak", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_void_callee_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_void_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "callee.arg"),
                        sink);
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 7), "RAX");
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_void_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 5), "RDI");
    builder.CreateCall(callee);
    llvm::Value *returned = loadRegister(builder, rax, "RAX", "returned");
    builder.CreateStore(returned, sink);
    builder.CreateRetVoid();
  }
  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Returns.emplace();
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["partial_void_callee"] = pin;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(demand.IrUnchanged,
                   "partial void demand analysis modified the module");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "partial void callee test left boundary nodes");
  callee = module.getFunction("partial_void_callee");
  caller = module.getFunction("partial_void_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "partial void callee/caller missing");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isVoidTy(),
                 "partial void callee was not kept void");
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getName() == "RDI.arg",
                 "partial void callee gained a RAX param or lost auto RDI "
                 "param");
    ok &= expect(!functionHasRegisterRead(*callee, rax),
                 "partial void callee kept a residual @RAX read");
  }
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "partial_void_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     call->getType()->isVoidTy(),
                 "partial void caller call did not stay (RDI) -> void");
    ok &= expect(functionHasRegisterRead(*caller, rax),
                 "blocked void callee return did not fall back to caller "
                 "@RAX read");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial void callee test");
}

// 部分覆盖（仅 params: ["RDI"]）钉死在有直接 caller 的内部 callee 上：
// 调用点按钉死形参重写（传 1 个 RDI 实参），同时 callee 自动推断的
// i64 返回值（RAX）必须保留，call 调用结果类型与返回值继续被 caller 消费。
bool testPartialPinnedParamsOnlyInternalCalleeCallSite() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-params-internal-callee", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_params_internal_callee_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_params_internal_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *arg =
        loadRegister(builder, rdi, "RDI", "callee.arg");
    builder.CreateStore(arg, sink);
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 42), "RAX");
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_params_internal_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 5), "RDI");
    builder.CreateCall(callee);
    llvm::Value *returned = loadRegister(builder, rax, "RAX", "returned");
    builder.CreateStore(returned, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Params.emplace();
  pin.Params->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["partial_params_internal_callee"] = pin;
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial params internal callee left boundary nodes");
  callee = module.getFunction("partial_params_internal_callee");
  caller = module.getFunction("partial_params_internal_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "partial params internal callee/caller missing");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isIntegerTy(64),
                 "params-only pin suppressed the callee auto return");
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(64) &&
                     callee->getArg(0)->getName() == "RDI.arg",
                 "params-only pin did not pin the callee RDI parameter");
  }
  if (caller != nullptr) {
    llvm::CallBase *call =
        findCallTo(*caller, "partial_params_internal_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     call->getType()->isIntegerTy(64),
                 "caller call site was not rewritten to (i64) -> i64");
    if (call != nullptr && call->arg_size() == 1) {
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      ok &= expect(constant != nullptr && constant->getZExtValue() == 5,
                   "caller call site did not forward pinned RDI argument");
    }
    ok &= expect(!functionHasRegisterRead(*caller, rax),
                 "caller kept a residual @RAX read after auto return keep");
  }
  ok &= expect(countLoadsOfGlobal(module, rdi) == 0,
               "partial params internal callee test kept a residual @RDI "
               "read");
  ok &= expect(countLoadsOfGlobal(module, rax) == 0,
               "partial params internal callee test kept a residual @RAX "
               "read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial params internal "
                   "callee test");
}

// 部分覆盖（仅 returns: []）的内部 callee + 直接 caller 缺少 stack+16
// 栈实参：refineInternalStackParams 必须截断缺失的栈形参，callee 与调用点
// 两侧都只保留可读前缀（RDI + stack+8），不得强留两边不对齐的 stack+16。
bool testPartialPinnedReturnsTruncatesMissingStackArgs() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-returns-stack-truncate", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_truncate_stack_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_returns_trunc_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *arg = loadRegister(builder, rdi, "RDI", "rdi.arg");
    builder.CreateStore(arg, sink);
    llvm::Value *spValue =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    for (uint64_t offset : {8ULL, 16ULL}) {
      llvm::Value *address = builder.CreateAdd(
          spValue, llvm::ConstantInt::get(i64Type, offset),
          "stack." + llvm::Twine(offset) + ".address");
      llvm::Value *loaded = builder.CreateLoad(
          i64Type, builder.CreateIntToPtr(address, ptrType),
          "stack." + llvm::Twine(offset) + ".load");
      builder.CreateStore(loaded, sink);
    }
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 9), "RAX");
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_returns_trunc_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *spValue =
        loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *adjusted = builder.CreateSub(
        spValue, llvm::ConstantInt::get(i64Type, 32), "RSP.adjust");
    storeRegister(builder, rsp, adjusted, "RSP");
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x11), "RDI");
    llvm::Value *slot0 = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 0),
        "outgoing.slot.0");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x100), slot0);
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Returns.emplace();
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["partial_returns_trunc_callee"] = pin;
  demandOptions.PinnedSignatures["partial_returns_trunc_caller"] = pin;
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial returns stack truncation left boundary nodes");
  callee = module.getFunction("partial_returns_trunc_callee");
  caller = module.getFunction("partial_returns_trunc_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "partial returns stack truncation functions missing");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isVoidTy(),
                 "partial returns truncation callee was not kept void");
    ok &= expect(callee->arg_size() == 2,
                 "missing stack+16 argument was not truncated from callee");
    if (callee->arg_size() == 2) {
      ok &= expect(callee->getArg(0)->getName() == "RDI.arg" &&
                       callee->getArg(1)->getName() == "stack+8.arg",
                   "truncated callee kept the wrong stack parameter prefix");
    }
  }
  if (caller != nullptr) {
    llvm::CallBase *call =
        findCallTo(*caller, "partial_returns_trunc_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "caller call site did not match the truncated stack param "
                 "prefix");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial returns stack "
                   "truncation test");
}

// returns: [] 钉死并配合 params: ["RDI"] 的内部 callee 在接口重建后保留
// 一个未使用的 RDI 形参；Phase 3 后置 DIE 必须通过 PinnedSignatures ->
// PinnedFunctionNames 保护钉死函数，不得删掉该形参或改写调用点。
bool testPartialPinnedReturnsProtectedFromDIE() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-returns-die-guard", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_die_guard_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_returns_die_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    // 函数体不读取 RDI：钉死的 RDI 形参在重建后的 IR 里完全未被使用，
    // 若后置 DIE 漏掉 PinnedFunctionNames 保护就会裁掉该形参。
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), sink);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "partial_returns_die_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 5), "RDI");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Params.emplace();
  pin.Params->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  pin.Returns.emplace();
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["partial_returns_die_callee"] = pin;
  demandOptions.PinnedSignatures["partial_returns_die_caller"] = pin;
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial returns DIE guard test left boundary nodes");
  callee = module.getFunction("partial_returns_die_callee");
  caller = module.getFunction("partial_returns_die_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "partial returns DIE guard functions missing");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isVoidTy(),
                 "partial returns DIE guard callee lost void return");
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getName() == "RDI.arg" &&
                     callee->getArg(0)->use_empty(),
                 "pinned returns: [] callee was not protected from DIE "
                 "parameter pruning");
  }
  if (caller != nullptr) {
    llvm::CallBase *call =
        findCallTo(*caller, "partial_returns_die_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "DIE rewrote the call site of a pinned returns: [] callee");
  }
  return ok && verifyOk(module,
                        "module failed verifier after partial returns DIE "
                        "guard test");
}

// 既有显式 params: [] 仍精确固定为 0 形参；不写 returns 时返回值仍自动推断。
bool testExplicitEmptyParamsPinFixesZeroParams() {
  llvm::LLVMContext context;
  llvm::Module module("interface-explicit-empty-params", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "explicit_empty_params_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto makeRoot = [&](llvm::StringRef name,
                      uint64_t returnConstant) -> llvm::Function * {
    llvm::Function *root = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "arg.value"),
                        sink);
    storeRegister(builder, rax,
                  llvm::ConstantInt::get(i64Type, returnConstant), "RAX");
    builder.CreateRetVoid();
    return root;
  };
  makeRoot("pinned_empty_params_auto_return_root", 3);
  makeRoot("pinned_empty_params_void_root", 4);

  notdec::bin2llvm::NativeSignaturePin paramsOnly;
  paramsOnly.Params.emplace();
  notdec::bin2llvm::NativeSignaturePin paramsAndVoid;
  paramsAndVoid.Params.emplace();
  paramsAndVoid.Returns.emplace();
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.PinnedSignatures["pinned_empty_params_auto_return_root"] =
      paramsOnly;
  demandOptions.PinnedSignatures["pinned_empty_params_void_root"] =
      paramsAndVoid;
  (void)notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.PinnedSignatures = demandOptions.PinnedSignatures;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "explicit empty params test left boundary nodes");
  llvm::Function *autoReturnRoot =
      module.getFunction("pinned_empty_params_auto_return_root");
  llvm::Function *voidRoot =
      module.getFunction("pinned_empty_params_void_root");
  ok &= expect(autoReturnRoot != nullptr && voidRoot != nullptr,
               "explicit empty params roots are missing");
  if (autoReturnRoot != nullptr) {
    ok &= expect(autoReturnRoot->arg_size() == 0,
                 "explicit params: [] did not pin zero parameters");
    ok &= expect(autoReturnRoot->getReturnType()->isIntegerTy(64),
                 "explicit params: [] suppressed the auto-inferred i64 "
                 "return");
  }
  if (voidRoot != nullptr) {
    ok &= expect(voidRoot->arg_size() == 0 &&
                     voidRoot->getReturnType()->isVoidTy(),
                 "explicit params: [] + returns: [] did not pin void()");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after explicit empty params test");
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

// 纯间接尾调用跳板（`movq (%rcx), %rax; jmpq *%rax`）+ CallsiteHints：
// params 必须把完全未触碰的 ForwardedEntry RDI/RSI/RDX 经 refreshCallsiteShapes
// 传播成跳板入口形参并转发给间接调用；显式 returns: [] 必须把跳板与间接调用
// 都定为 void，不能残留 RAX 返回槽或 clobber_read。post-rewrite-peephole 再把
// 函数指针加载从 load i64+inttoptr 提升为 load ptr，保住指针 provenance。
bool testIndirectTailTrampolineHintsForwardParamsAndVoidReturn() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-tail-trampoline-hint", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  llvm::Function *trampoline = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "indirect_tail_trampoline", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", trampoline));
  llvm::Value *rcxValue = loadRegister(builder, rcx, "RCX", "rcx.value");
  llvm::Value *ramPointer =
      builder.CreateIntToPtr(rcxValue, ptrType, "ram.ptr");
  llvm::LoadInst *fpBits =
      builder.CreateLoad(i64Type, ramPointer, "fp.bits");
  storeRegister(builder, rax, fpBits, "RAX");
  llvm::Value *fnPointer =
      builder.CreateIntToPtr(fpBits, ptrType, "fn.ptr");
  llvm::CallInst *tail = builder.CreateCall(
      llvm::FunctionType::get(voidType, {}, false), fnPointer);
  tail->setTailCall(true);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "indirect_tail_trampoline";
  hint.Block = "entry";
  hint.Indirect = true;
  hint.Occurrence = 0;
  hint.Params = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RDI", 64}, {"RSI", 64}, {"RDX", 64}};
  hint.Returns = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{};

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  // Phase 1 固化的 !notdec.callsite_indirect_returns_hint 必须单独驱动
  // Phase 2：即使不把 CallsiteHints 再传一次，间接调用也不能落回 ABI 返回槽。
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  bool ok = expect(demand.IrUnchanged,
                   "indirect trampoline demand analysis modified the module");
  bool sawTrampolineShape = false;
  for (const notdec::bin2llvm::NativeRegisterDemandShapeFacts &shape :
       demand.Shapes) {
    if (shape.FunctionName != "indirect_tail_trampoline") {
      continue;
    }
    sawTrampolineShape = true;
    ok &= expect(shape.Params == 4,
                 "demand shape did not see the hinted forwarded params");
    ok &= expect(shape.Returns == 0,
                 "demand shape kept a return slot despite returns: []");
  }
  ok &= expect(sawTrampolineShape,
               "demand summary is missing the trampoline shape");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "indirect trampoline rewrite left boundary nodes");
  trampoline = module.getFunction("indirect_tail_trampoline");
  ok &= expect(trampoline != nullptr, "indirect tail trampoline disappeared");
  if (trampoline == nullptr) {
    return false;
  }
  ok &= expect(trampoline->getReturnType()->isVoidTy(),
               "explicit returns: [] did not force the trampoline void");
  ok &= expect(trampoline->arg_size() == 4,
               "trampoline did not expose RDI/RSI/RDX/RCX entry params");
  const llvm::CallBase *indirectTailCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*trampoline)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == nullptr &&
        !notdec::bin2llvm::parseNativeRegisterBoundary(*call).has_value()) {
      indirectTailCall = call;
    }
  }
  ok &= expect(indirectTailCall != nullptr,
               "typed indirect tail call disappeared");
  if (indirectTailCall != nullptr) {
    ok &= expect(indirectTailCall->isTailCall(),
                 "typed indirect trampoline lost its tail-call marker");
    ok &= expect(indirectTailCall->getType()->isVoidTy(),
                 "explicit returns: [] did not force the indirect call void");
    ok &= expect(indirectTailCall->arg_size() == 3,
                 "hint params were not forwarded as three call arguments");
    if (indirectTailCall->arg_size() == 3 && trampoline->arg_size() == 4) {
      for (unsigned index = 0; index < 3; ++index) {
        ok &= expect(
            indirectTailCall->getArgOperand(index) ==
                trampoline->getArg(index),
            "hinted param was not forwarded from the trampoline entry arg");
      }
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*trampoline)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rsi) &&
                     !instructionTouchesRegister(inst, rdx) &&
                     !instructionTouchesRegister(inst, rcx) &&
                     !instructionTouchesRegister(inst, rax),
                 "indirect trampoline kept a register interface access");
  }

  notdec::bin2llvm::NativeRegisterPostRewritePeepholeSummary peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);
  ok &= expect(peephole.FunctionPointerLoadsLifted == 1,
               "indirect call target load was not lifted to load ptr");
  bool hasPointerTargetLoad = false;
  for (const llvm::Instruction &inst : llvm::instructions(*trampoline)) {
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load != nullptr && load->getType()->isPointerTy()) {
      hasPointerTargetLoad = true;
    }
  }
  ok &= expect(hasPointerTargetLoad,
               "indirect call target is still loaded as an integer");
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect tail trampoline hint");
}

// Phase 3 仅靠 Phase 1 固化的 !notdec.callsite_indirect_returns_hint 启动
// （不传 Options.CallsiteHints）：returns: [] 必须强制 void，非空 returns
// 也必须照常生效，且 finalize 后临时 metadata 清理干净。
bool testIndirectReturnHintMetadataOnlyPhase3() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-returns-metadata-only", context);
  attachTestAbi(module);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionPointer = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "metadata_indirect_fp");
  llvm::FunctionType *callType =
      llvm::FunctionType::get(voidType, {}, false);

  auto makeCaller = [&](llvm::StringRef name) {
    llvm::Function *caller = llvm::Function::Create(
        callType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(callType, functionPointer, {});
    builder.CreateRetVoid();
    return caller;
  };
  makeCaller("metadata_void_caller");
  makeCaller("metadata_ret_caller");

  notdec::bin2llvm::NativeCallsiteHint voidHint;
  voidHint.Caller = "metadata_void_caller";
  voidHint.Block = "entry";
  voidHint.Indirect = true;
  voidHint.Occurrence = 0;
  voidHint.Returns =
      std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{};
  notdec::bin2llvm::NativeCallsiteHint retHint;
  retHint.Caller = "metadata_ret_caller";
  retHint.Block = "entry";
  retHint.Indirect = true;
  retHint.Occurrence = 0;
  retHint.Returns = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RAX", 64}};

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {voidHint, retHint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  const bool metadataPresentBefore = moduleHasInstructionMetadata(
      module, "notdec.callsite_indirect_returns_hint");

  // 故意不填 rewriteOptions.CallsiteHints：Phase 3 只能依赖 metadata。
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  auto findIndirectCall = [&](llvm::StringRef name) -> const llvm::CallBase * {
    llvm::Function *function = module.getFunction(name);
    if (function == nullptr) {
      return nullptr;
    }
    for (const llvm::Instruction &inst : llvm::instructions(*function)) {
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledFunction() == nullptr) {
        return call;
      }
    }
    return nullptr;
  };
  const llvm::CallBase *voidCall = findIndirectCall("metadata_void_caller");
  const llvm::CallBase *retCall = findIndirectCall("metadata_ret_caller");
  bool ok = expect(metadataPresentBefore,
                   "Phase 1 did not attach indirect returns hint metadata");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "metadata-only Phase 3 rewrite left boundary nodes");
  ok &= expect(voidCall != nullptr,
               "metadata returns: [] indirect call disappeared");
  ok &= expect(retCall != nullptr,
               "metadata returns RAX indirect call disappeared");
  if (voidCall != nullptr) {
    ok &= expect(voidCall->getFunctionType()->getReturnType()->isVoidTy(),
                 "metadata returns: [] did not force void return type");
  }
  if (retCall != nullptr) {
    ok &= expect(retCall->getFunctionType()->getReturnType() == i64Type,
                 "metadata returns RAX did not force i64 return type");
  }
  ok &= expect(!moduleHasInstructionMetadata(
                   module, "notdec.callsite_indirect_returns_hint"),
               "!notdec.callsite_indirect_returns_hint survived finalize");
  return ok && verifyOk(
                   module,
                   "module failed verifier after metadata-only indirect returns");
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

// Build `load (load (receiver) + slot)` and return the indirect call.  A missing
// slot offset models the vtable slot-0 form `movq (%rdi), %rax; call *(%rax)`.
llvm::CallInst *buildTwoLevelVcall(llvm::IRBuilder<> &builder,
                                   llvm::GlobalVariable *receiver,
                                   std::optional<uint64_t> slotOffset,
                                   bool tailCall) {
  llvm::LLVMContext &context = builder.getContext();
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *pointerType = llvm::PointerType::get(context, 0);
  std::string registerName = receiver->getName().str();
  llvm::Value *receiverValue =
      loadRegister(builder, receiver, registerName,
                   registerName + ".value");
  llvm::Value *vtablePointer = builder.CreateIntToPtr(receiverValue, pointerType);
  llvm::Value *vptr = builder.CreateLoad(i64Type, vtablePointer,
                                         registerName + ".vptr");
  llvm::Value *slot = vptr;
  if (slotOffset.has_value()) {
    slot = builder.CreateAdd(
        vptr, llvm::ConstantInt::get(i64Type, *slotOffset),
        registerName + ".slot");
  }
  llvm::Value *fnPointer = builder.CreateIntToPtr(slot, pointerType);
  llvm::Value *fn = builder.CreateLoad(i64Type, fnPointer,
                                       registerName + ".fn");
  llvm::CallInst *call = builder.CreateCall(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      builder.CreateIntToPtr(fn, pointerType));
  if (tailCall) {
    call->setTailCall(true);
  }
  return call;
}

const llvm::CallBase *findIndirectCall(const llvm::Function &function) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == nullptr) {
      return call;
    }
  }
  return nullptr;
}

// 两级解引用虚调用 `load(load(@RDI)+8)`：普通调用与 tail call 都必须把
// @RDI 承载的对象指针作为第一个 `%RDI.arg` 实参传给被调函数，且不再残留
// 任何 RDI 寄存器读。
bool testTwoLevelVcallIndirectTailAndDirectPassesRdi() {
  llvm::LLVMContext context;
  llvm::Module module("interface-two-level-vcall-rdi", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *tailCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "two_level_tail_caller",
      module);
  llvm::IRBuilder<> tailBuilder(
      llvm::BasicBlock::Create(context, "entry", tailCaller));
  llvm::CallInst *tailCall =
      buildTwoLevelVcall(tailBuilder, rdi, uint64_t{8}, true);
  tailBuilder.CreateRetVoid();

  llvm::Function *directCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "two_level_direct_caller",
      module);
  llvm::IRBuilder<> directBuilder(
      llvm::BasicBlock::Create(context, "entry", directCaller));
  buildTwoLevelVcall(directBuilder, rdi, uint64_t{8}, false);
  directBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  for (llvm::StringRef name :
       {"two_level_tail_caller", "two_level_direct_caller"}) {
    llvm::Function *function = module.getFunction(name);
    ok &= expect(function != nullptr, "two-level caller is missing");
    if (function == nullptr) {
      continue;
    }
    const llvm::CallBase *indirectCall = findIndirectCall(*function);
    ok &= expect(indirectCall != nullptr,
                 "two-level indirect call disappeared");
    if (indirectCall != nullptr) {
      ok &= expect(indirectCall->arg_size() == 1,
                   "two-level indirect call did not take the receiver");
      ok &= expect(function->arg_size() == 1,
                   "two-level caller did not expose the receiver argument");
      if (indirectCall->arg_size() == 1 && function->arg_size() == 1) {
        ok &= expect(indirectCall->getArgOperand(0) == function->getArg(0),
                     "two-level indirect call did not pass the RDI argument");
      }
    }
    if (function == tailCaller) {
      ok &= expect(indirectCall != nullptr && indirectCall->isTailCall(),
                   "typed two-level tail call lost its marker");
    }
    for (const llvm::Instruction &inst : llvm::instructions(*function)) {
      ok &= expect(!instructionTouchesRegister(inst, rdi),
                   "two-level indirect call kept an RDI register read");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after two-level RDI vcall");
}

// 虚表槽 0：`load(load(@RDI))` 没有中间常量偏移，也必须识别为两级虚调用并
// 把接收者 RDI 作为实参。
bool testTwoLevelVcallZeroOffsetSlotPassesRdi() {
  llvm::LLVMContext context;
  llvm::Module module("interface-two-level-vcall-slot-zero", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "two_level_slot_zero",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  buildTwoLevelVcall(builder, rdi, std::nullopt, false);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("two_level_slot_zero");
  ok &= expect(caller != nullptr, "slot-zero caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "slot-zero indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 1,
                 "slot-zero indirect call did not take the receiver");
    ok &= expect(caller->arg_size() == 1,
                 "slot-zero caller did not expose the receiver argument");
    if (indirectCall->arg_size() == 1 && caller->arg_size() == 1) {
      ok &= expect(indirectCall->getArgOperand(0) == caller->getArg(0),
                   "slot-zero indirect call did not pass the RDI argument");
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi),
                 "slot-zero indirect call kept an RDI register read");
  }
  return ok && verifyOk(
                   module, "module failed verifier after slot-zero vcall");
}

// 接收者在 RSI、但函数入口已经使用过 RDI：证据前缀必须是 (RDI, RSI)，
// 间接调用接收两个实参且不再残留寄存器读。
bool testTwoLevelVcallRsiWithUsedRdiPassesTwoArgs() {
  llvm::LLVMContext context;
  llvm::Module module("interface-two-level-vcall-rsi-used-rdi", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "two_level_rdi_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "two_level_rsi_used_rdi",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Value *rdiValue = loadRegister(builder, rdi, "RDI", "rdi.used");
  builder.CreateStore(rdiValue, sink);
  buildTwoLevelVcall(builder, rsi, uint64_t{24}, false);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("two_level_rsi_used_rdi");
  ok &= expect(caller != nullptr, "RSI two-level caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "RSI two-level indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 2,
                 "RSI two-level indirect call did not take (RDI, RSI)");
    ok &= expect(caller->arg_size() == 2,
                 "RSI two-level caller did not expose two arguments");
    if (indirectCall->arg_size() == 2 && caller->arg_size() == 2) {
      ok &= expect(indirectCall->getArgOperand(0) == caller->getArg(0) &&
                       indirectCall->getArgOperand(1) == caller->getArg(1),
                   "RSI two-level indirect call did not forward both args");
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rsi),
                 "RSI two-level indirect call kept a register read");
  }
  return ok && verifyOk(
                   module, "module failed verifier after RSI vcall");
}

// 接收者在 RSI、但 RDI 从未被函数读写：前缀护栏必须拦截，不能为了凑
// (RDI, RSI) 前缀凭空造一个 RDI 入口读。
bool testTwoLevelVcallRsiWithUnusedRdiBlockedByGuard() {
  llvm::LLVMContext context;
  llvm::Module module("interface-two-level-vcall-rsi-unused-rdi", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "two_level_rsi_unused_rdi",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  buildTwoLevelVcall(builder, rsi, uint64_t{24}, false);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("two_level_rsi_unused_rdi");
  ok &= expect(caller != nullptr, "unused-RDI caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "unused-RDI indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 0,
                 "guard fabricated arguments from an unused RDI entry");
  }
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi),
                 "guard fabricated an RDI register read");
  }
  return ok && verifyOk(
                   module, "module failed verifier after unused-RDI guard");
}

// 单级加载 `load(@RDI + 8)` 是普通回调字段，不是两级虚表解引用：不能套用
// receiver 前缀规则，间接调用保持 0 参。
bool testSingleLevelCallbackFieldNotTreatedAsVcall() {
  llvm::LLVMContext context;
  llvm::Module module("interface-single-level-callback", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "single_level_callback",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *base = loadRegister(builder, rdi, "RDI", "rdi.base");
  llvm::Value *field = builder.CreateAdd(
      base, llvm::ConstantInt::get(i64Type, 8), "callback.field");
  llvm::Value *fn = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(field, pointerType), "callback.fn");
  builder.CreateCall(voidType,
                     builder.CreateIntToPtr(fn, pointerType), {});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("single_level_callback");
  ok &= expect(caller != nullptr, "single-level caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "single-level indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 0,
                 "single-level callback field was treated as a vcall");
  }
  return ok && verifyOk(
                   module, "module failed verifier after single-level field");
}

// 两级加载之后、间接调用之前插入普通外部调用：RDI 会被 ABI clobber，
// 旧的两级加载基址不能当成未改写 receiver 传给间接调用。
bool testTwoLevelVcallBlockedByClobberBetweenLoadAndCall() {
  llvm::LLVMContext context;
  llvm::Module module("interface-two-level-vcall-clobber", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *clobber = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "clobber_rdi", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "two_level_clobber",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *base = loadRegister(builder, rdi, "RDI", "rdi.base");
  llvm::Value *vptr = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(base, pointerType), "rdi.vptr");
  llvm::Value *slot = builder.CreateAdd(
      vptr, llvm::ConstantInt::get(i64Type, 8), "rdi.slot");
  llvm::Value *fn = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(slot, pointerType), "rdi.fn");
  builder.CreateCall(clobber);
  builder.CreateCall(voidType,
                     builder.CreateIntToPtr(fn, pointerType), {});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("two_level_clobber");
  ok &= expect(caller != nullptr, "clobber caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "clobbered two-level indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 0,
                 "stale RDI base was passed across an ABI clobber");
  }
  return ok && verifyOk(
                   module, "module failed verifier after vcall clobber");
}

// 同基本块内未前向的临时寄存器 store-to-load（hexx64 FUN_4f870）：
//   %vptr = load(inttoptr(%RDI)); store %vptr, @RAX; %rax = load @RAX;
//   %fn = load(inttoptr(%rax + 56)); call %fn()
// 匹配两级虚调用时必须穿透 @RAX 的 store-to-load，仍把 RDI 接收者作为
// `%RDI.arg` 传给间接调用，且重写后不残留寄存器读。
bool testTwoLevelVcallThroughScratchRegisterStoreLoad() {
  llvm::LLVMContext context;
  llvm::Module module("interface-two-level-vcall-scratch-register", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "two_level_scratch_register", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *receiver = loadRegister(builder, rdi, "RDI", "rdi.value");
  llvm::Value *vptr = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(receiver, pointerType), "rdi.vptr");
  storeRegister(builder, rax, vptr, "RAX");
  llvm::Value *scratch = loadRegister(builder, rax, "RAX", "rax.scratch");
  llvm::Value *slot = builder.CreateAdd(
      scratch, llvm::ConstantInt::get(i64Type, 56), "rax.slot");
  llvm::Value *fn = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(slot, pointerType), "rax.fn");
  builder.CreateCall(voidType, builder.CreateIntToPtr(fn, pointerType));
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("two_level_scratch_register");
  ok &= expect(caller != nullptr, "scratch-register caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "scratch-register indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 1,
                 "scratch-register indirect call did not take the receiver");
    ok &= expect(
        caller->arg_size() == 1,
        "scratch-register caller did not expose the receiver argument");
    if (indirectCall->arg_size() == 1 && caller->arg_size() == 1) {
      ok &= expect(
          indirectCall->getArgOperand(0) == caller->getArg(0),
          "scratch-register indirect call did not pass the RDI argument");
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rax),
                 "scratch-register two-level call kept a register read");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after scratch-register vcall");
}

enum class TypeSlotOffsetOp { Add, Or, Gep };

// Build a bounded multi-level type-slot dispatch chain
//   %fn = load (load (... load(receiver + off0) ... + offLast))
// Optionally stage the loaded target through a scratch register
// (`store %fn, @RDX; %rdx = load @RDX; call %rdx`) to model `call rdx`.
// When TypeSlotOffsetOp::Gep is selected every non-zero byte offset must be a
// multiple of 8 because it is expressed as an i64-element GEP index.
llvm::CallInst *buildTypeSlotVcall(llvm::IRBuilder<> &builder,
                                   llvm::GlobalVariable *receiver,
                                   llvm::GlobalVariable *targetReg,
                                   llvm::ArrayRef<uint64_t> offsets,
                                   TypeSlotOffsetOp op) {
  llvm::LLVMContext &context = builder.getContext();
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *pointerType = llvm::PointerType::get(context, 0);
  std::string baseName = receiver->getName().str();
  llvm::Value *current =
      loadRegister(builder, receiver, baseName, baseName + ".value");
  llvm::Value *fn = nullptr;
  for (size_t index = 0; index < offsets.size(); ++index) {
    uint64_t offset = offsets[index];
    llvm::Value *pointer = nullptr;
    if (offset == 0) {
      pointer = builder.CreateIntToPtr(current, pointerType);
    } else if (op == TypeSlotOffsetOp::Gep) {
      llvm::Value *basePtr = builder.CreateIntToPtr(current, pointerType);
      pointer = builder.CreateGEP(
          i64Type, basePtr,
          llvm::ConstantInt::get(i64Type, offset / 8),
          baseName + ".gep" + std::to_string(index));
    } else {
      llvm::Value *address = builder.CreateBinOp(
          op == TypeSlotOffsetOp::Or ? llvm::Instruction::Or
                                     : llvm::Instruction::Add,
          current, llvm::ConstantInt::get(i64Type, offset),
          baseName + ".addr" + std::to_string(index));
      pointer = builder.CreateIntToPtr(address, pointerType);
    }
    fn = builder.CreateLoad(i64Type, pointer,
                            baseName + ".load" + std::to_string(index));
    current = fn;
  }
  if (targetReg != nullptr) {
    std::string targetName = targetReg->getName().str();
    storeRegister(builder, targetReg, fn, targetName);
    fn = loadRegister(builder, targetReg, targetName,
                      targetName + ".call_target");
  }
  auto *callType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  return builder.CreateCall(callType,
                            builder.CreateIntToPtr(fn, pointerType));
}

// CPython 3 层 type-slot 派发：
//   *( *( *(RDI+8) + 80 ) + 0 ) 载入 RDX 后 `call rdx`，RSI 是未写透传入口值。
// 必须推断为仅 1 参 [RDI]，绝不把未写的 RSI 或装目标地址的 RDX 当实参。
bool testThreeLevelTypeSlotVcallUntouchedRsiOnlyRdi() {
  llvm::LLVMContext context;
  llvm::Module module("interface-three-level-type-slot-rdi", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "three_level_type_slot",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  buildTypeSlotVcall(builder, rdi, rdx, {8, 80, 0},
                     TypeSlotOffsetOp::Add);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("three_level_type_slot");
  ok &= expect(caller != nullptr, "three-level caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "three-level indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 1,
                 "three-level indirect call did not take only RDI");
    ok &= expect(caller->arg_size() == 1,
                 "three-level caller did not expose only the receiver");
    if (indirectCall->arg_size() == 1 && caller->arg_size() == 1) {
      ok &= expect(indirectCall->getArgOperand(0) == caller->getArg(0),
                   "three-level indirect call did not pass the RDI argument");
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rsi) &&
                     !instructionTouchesRegister(inst, rdx),
                 "three-level indirect call kept a register read");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after three-level type-slot vcall");
}

// CPython 3 层 type-slot 派发 + 真 2 参 `RDI, RSI`：RSI 在本函数被显式写入，
// 目标指针仍在 RDX 后 `call rdx`。必须推断为 2 参 [RDI, RSI]：不误删 RSI，
// 也不把 RDX 当第 3 参。这里用 GEP 常量偏移路径覆盖非 Add 形式。
bool testThreeLevelTypeSlotVcallExplicitTwoArgs() {
  llvm::LLVMContext context;
  llvm::Module module("interface-three-level-type-slot-two-args", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "three_level_explicit_two_args", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Value *rsiEntry = loadRegister(builder, rsi, "RSI", "rsi.entry");
  llvm::Value *rsiNext =
      builder.CreateAdd(rsiEntry, llvm::ConstantInt::get(i64Type, 1),
                        "rsi.next");
  storeRegister(builder, rsi, rsiNext, "RSI");
  buildTypeSlotVcall(builder, rdi, rdx, {8, 80, 0},
                     TypeSlotOffsetOp::Gep);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("three_level_explicit_two_args");
  ok &= expect(caller != nullptr, "two-arg type-slot caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "two-arg type-slot indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 2,
                 "two-arg type-slot indirect call did not take (RDI, RSI)");
    ok &= expect(caller->arg_size() == 2,
                 "two-arg type-slot caller did not expose two arguments");
    if (indirectCall->arg_size() == 2 && caller->arg_size() == 2) {
      // RDI 接收者原样转发；RSI 是本函数显式写过的值（rsiEntry + 1），
      // 因此第二个实参是从 caller RSI 形参派生出来的计算值。
      auto derivesFrom = [](const llvm::Value *value,
                            const llvm::Value *root) {
        llvm::SmallPtrSet<const llvm::Value *, 16> seen;
        llvm::SmallVector<const llvm::Value *, 16> worklist{value};
        while (!worklist.empty()) {
          const llvm::Value *current = worklist.pop_back_val();
          if (current == nullptr || !seen.insert(current).second) {
            continue;
          }
          if (current == root) {
            return true;
          }
          const auto *inst = llvm::dyn_cast<llvm::Instruction>(current);
          if (inst == nullptr || llvm::isa<llvm::CallBase>(inst)) {
            continue;
          }
          for (const llvm::Value *operand : inst->operand_values()) {
            worklist.push_back(operand);
          }
        }
        return false;
      };
      ok &= expect(indirectCall->getArgOperand(0) == caller->getArg(0),
                   "two-arg type-slot call did not forward the RDI receiver");
      ok &= expect(derivesFrom(indirectCall->getArgOperand(1),
                               caller->getArg(1)),
                   "two-arg type-slot call did not forward the written RSI");
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rsi) &&
                     !instructionTouchesRegister(inst, rdx),
                 "two-arg type-slot indirect call kept a register read");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after two-arg type-slot vcall");
}

// 4 层 type-slot 派发（每层都带常量偏移，且用 Or 形式表达偏移）+ 只有
// RDI 入口透传：仍必须匹配并推断为 1 参 [RDI]。
bool testFourLevelTypeSlotVcallThroughRdi() {
  llvm::LLVMContext context;
  llvm::Module module("interface-four-level-type-slot-rdi", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "four_level_type_slot",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  buildTypeSlotVcall(builder, rdi, rdx, {8, 80, 16, 32},
                     TypeSlotOffsetOp::Or);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("four_level_type_slot");
  ok &= expect(caller != nullptr, "four-level caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "four-level indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 1,
                 "four-level indirect call did not take only RDI");
    ok &= expect(caller->arg_size() == 1,
                 "four-level caller did not expose only the receiver");
    if (indirectCall->arg_size() == 1 && caller->arg_size() == 1) {
      ok &= expect(indirectCall->getArgOperand(0) == caller->getArg(0),
                   "four-level indirect call did not pass the RDI argument");
    }
  }
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    ok &= expect(!instructionTouchesRegister(inst, rdi) &&
                     !instructionTouchesRegister(inst, rsi) &&
                     !instructionTouchesRegister(inst, rdx),
                 "four-level indirect call kept a register read");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after four-level type-slot vcall");
}

// 负例：单层回调 `*(RDI + 16)`，RDI 没有其它使用且无本地写。loadDepth == 1
// 绝不能匹配为多级 vcall，否则前缀护栏会把 RDI 入口值拉成 1 个实参。
bool testSingleLevelCallbackWithOffsetNotVcall() {
  llvm::LLVMContext context;
  llvm::Module module("interface-single-level-callback-offset", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "single_level_offset_callback", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *base = loadRegister(builder, rdi, "RDI", "rdi.base");
  llvm::Value *field = builder.CreateAdd(
      base, llvm::ConstantInt::get(i64Type, 16), "callback.field");
  llvm::Value *fn = builder.CreateLoad(
      i64Type, builder.CreateIntToPtr(field, pointerType), "callback.fn");
  builder.CreateCall(voidType,
                     builder.CreateIntToPtr(fn, pointerType), {});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);

  bool ok = summary.RemainingBoundaryNodes == 0;
  caller = module.getFunction("single_level_offset_callback");
  ok &= expect(caller != nullptr, "single-level offset caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*caller);
  ok &= expect(indirectCall != nullptr,
               "single-level offset indirect call disappeared");
  if (indirectCall != nullptr) {
    ok &= expect(indirectCall->arg_size() == 0,
                 "single-level callback field was treated as a multi-level vcall");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after single-level offset callback");
}

// SysV x86-64 的 XMM0_Qa 浮点 ABI 槽：输入/输出都指向 512 位的 @ZMM0。
// storageUnitName 会把 XMM0_Qa 映射到提升后最大重叠的 @ZMM0。
void attachXmm0FloatTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__zmm0_float_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 4;
  input.MaxSize = 8;
  input.MetaType = "float";
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "XMM0_Qa";
  input.Storage.Space = "register";
  abi.Inputs.push_back(input);

  notdec::bin2llvm::NativeAbiParamEntry output = input;
  abi.Outputs.push_back(output);

  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "XMM0";
  killed.Storage.Space = "register";
  abi.Effects.push_back(killed);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

bool hasRegisterReadInstruction(const llvm::Function &function,
                                llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return false;
  }
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == global) {
        return true;
      }
    }
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> partial =
              notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
        if (partial->Global == global) {
          return true;
        }
      }
    }
  }
  return false;
}

bool hasRegisterReadInstructionNamed(const llvm::Function &function,
                                     llvm::StringRef name) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
              load->getPointerOperand()->stripPointerCasts())) {
        if (global->getName() == name) {
          return true;
        }
      }
    }
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> partial =
              notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
        if (partial->Global->getName() == name) {
          return true;
        }
      }
    }
  }
  return false;
}

const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *
demandRegisterFacts(const notdec::bin2llvm::NativeRegisterDemandSummary &summary,
                    llvm::StringRef functionName, llvm::StringRef registerName) {
  for (const auto &function : summary.Functions) {
    if (function.FunctionName != functionName) {
      continue;
    }
    auto it = function.Registers.find(registerName.str());
    return it == function.Registers.end() ? nullptr : &it->second;
  }
  return nullptr;
}

// XMM0_Qa 的 ABI 槽宽是 64 位（maxsize=8），但 callee 只观察 ZMM0[0:32)，
// 形参必须是 float；否则调用点要为 [32:64) 补 ZMM0.arg.gap_read。
bool testFloat32ZmmParamStaysFloatWithoutGapRead() {
  llvm::LLVMContext context;
  llvm::Module module("interface-zmm0-float32-param", context);
  attachXmm0FloatTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "zmm0_float32_param_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, zmm->getType(), i32, 512, 32);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, zmm->getType(), i32, 512, 32);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "zmm0_float32_param_callee",
      module);
  llvm::IRBuilder<> calleeBuilder(
      llvm::BasicBlock::Create(context, "entry", callee));
  llvm::Value *lowBits = calleeBuilder.CreateCall(
      partialRead32,
      {zmm, llvm::ConstantInt::get(i64, 0)}, "zmm0.low32");
  llvm::Value *lowFloat =
      calleeBuilder.CreateBitCast(lowBits, floatType, "zmm0.float");
  llvm::Value *sum = calleeBuilder.CreateFAdd(
      lowFloat, llvm::ConstantFP::get(floatType, 1.0), "zmm0.sum");
  calleeBuilder.CreateStore(
      calleeBuilder.CreateBitCast(sum, i32, "zmm0.sum.bits"), sink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "zmm0_float32_param_caller",
      module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  // 模拟 movss：写低 32 位，并把 XMM0[32:128) 清零。
  callerBuilder.CreateCall(
      partialWrite32,
      {zmm, llvm::ConstantInt::get(i32, 0x3f800000),
       llvm::ConstantInt::get(i64, 0)});
  for (uint64_t offset : {32u, 64u, 96u}) {
    callerBuilder.CreateCall(
        partialWrite32,
        {zmm, llvm::ConstantInt::get(i32, 0),
         llvm::ConstantInt::get(i64, offset)});
  }
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("zmm0_float32_param_callee");
  caller = module.getFunction("zmm0_float32_param_caller");
  zmm = module.getGlobalVariable("ZMM0");
  ok &= expect(callee != nullptr && caller != nullptr,
               "ZMM0 float32 param callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->arg_size() == 1,
               "float32 ZMM0 entry did not become exactly one parameter");
  if (callee->arg_size() == 1) {
    ok &= expect(callee->getArg(0)->getType()->isFloatTy(),
                 "float32 ZMM0 parameter widened to double");
  }
  llvm::CallBase *call = findCallTo(*caller, "zmm0_float32_param_callee");
  ok &= expect(call != nullptr,
               "float32 ZMM0 caller did not keep the callee call");
  if (call != nullptr) {
    ok &= expect(call->arg_size() == 1,
                 "float32 ZMM0 callsite did not pass exactly one argument");
    if (call->arg_size() == 1) {
      ok &= expect(call->getArgOperand(0)->getType()->isFloatTy(),
                   "float32 ZMM0 callsite passed a non-float argument");
    }
    ok &= expect(!call->getName().contains("ZMM0.arg.gap_read"),
                 "float32 ZMM0 callsite emitted a named gap_read");
  }
  ok &= expect(!hasRegisterReadInstruction(*callee, zmm),
               "float32 ZMM0 callee kept a register read");
  ok &= expect(!hasRegisterReadInstruction(*caller, zmm),
               "float32 ZMM0 caller kept a register read or gap_read");
  return ok && verifyOk(module,
                        "module failed verifier after float32 ZMM0 param test");
}

// 返回值方向同理：callee 只写 ZMM0[0:32)，调用者只读回低 32 位，
// 返回通道必须是 float，而不是按 ABI 槽最大宽度扩成 double。
bool testFloat32ZmmReturnStaysFloatWithoutGapRead() {
  llvm::LLVMContext context;
  llvm::Module module("interface-zmm0-float32-return", context);
  attachXmm0FloatTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "zmm0_float32_return_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, zmm->getType(), i32, 512, 32);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, zmm->getType(), i32, 512, 32);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "zmm0_float32_return_callee",
      module);
  llvm::IRBuilder<> calleeBuilder(
      llvm::BasicBlock::Create(context, "entry", callee));
  calleeBuilder.CreateCall(
      partialWrite32,
      {zmm, llvm::ConstantInt::get(i32, 0x40000000),
       llvm::ConstantInt::get(i64, 0)});
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "zmm0_float32_return_caller", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  callerBuilder.CreateCall(callee);
  llvm::Value *returned = callerBuilder.CreateCall(
      partialRead32,
      {zmm, llvm::ConstantInt::get(i64, 0)}, "zmm0.returned");
  callerBuilder.CreateStore(returned, sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("zmm0_float32_return_callee");
  caller = module.getFunction("zmm0_float32_return_caller");
  zmm = module.getGlobalVariable("ZMM0");
  ok &= expect(callee != nullptr && caller != nullptr,
               "ZMM0 float32 return callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->getReturnType()->isFloatTy(),
               "float32 ZMM0 return widened to double");
  llvm::CallBase *call = findCallTo(*caller, "zmm0_float32_return_callee");
  ok &= expect(call != nullptr,
               "float32 ZMM0 return caller did not keep the callee call");
  if (call != nullptr) {
    ok &= expect(call->getType()->isFloatTy(),
                 "float32 ZMM0 callsite return is not float");
    ok &= expect(!call->getName().contains("ZMM0.arg.gap_read"),
                 "float32 ZMM0 return callsite emitted a named gap_read");
  }
  ok &= expect(!hasRegisterReadInstruction(*callee, zmm),
               "float32 ZMM0 return callee kept a register read");
  ok &= expect(!hasRegisterReadInstruction(*caller, zmm),
               "float32 ZMM0 return caller kept a register read or gap_read");
  return ok &&
         verifyOk(module,
                  "module failed verifier after float32 ZMM0 return test");
}

// 负例：只观察 bit 63 时相对槽起点的最高活跃位仍是 64，必须保持 double，
// 绝不能因为“低 32 位之外”就误窄成 float。
bool testDouble64ZmmParamStaysDouble() {
  llvm::LLVMContext context;
  llvm::Module module("interface-zmm0-double64-param", context);
  attachXmm0FloatTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "zmm0_double64_param_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *partialRead64 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, zmm->getType(), i64, 512, 64);
  llvm::Function *partialWrite64 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, zmm->getType(), i64, 512, 64);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "zmm0_double64_param_callee",
      module);
  llvm::IRBuilder<> calleeBuilder(
      llvm::BasicBlock::Create(context, "entry", callee));
  llvm::Value *lowBits = calleeBuilder.CreateCall(
      partialRead64,
      {zmm, llvm::ConstantInt::get(i64, 0)}, "zmm0.low64");
  llvm::Value *sign = calleeBuilder.CreateLShr(
      lowBits, llvm::ConstantInt::get(i64, 63), "zmm0.sign");
  calleeBuilder.CreateStore(sign, sink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "zmm0_double64_param_caller",
      module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  callerBuilder.CreateCall(
      partialWrite64,
      {zmm, llvm::ConstantInt::get(i64, 0x8000000000000000ULL),
       llvm::ConstantInt::get(i64, 0)});
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("zmm0_double64_param_callee");
  caller = module.getFunction("zmm0_double64_param_caller");
  zmm = module.getGlobalVariable("ZMM0");
  ok &= expect(callee != nullptr && caller != nullptr,
               "ZMM0 double64 param callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->arg_size() == 1,
               "double64 ZMM0 entry did not become exactly one parameter");
  if (callee->arg_size() == 1) {
    ok &= expect(callee->getArg(0)->getType()->isDoubleTy(),
                 "double64 ZMM0 parameter was incorrectly narrowed to float");
  }
  llvm::CallBase *call = findCallTo(*caller, "zmm0_double64_param_callee");
  ok &= expect(call != nullptr,
               "double64 ZMM0 caller did not keep the callee call");
  if (call != nullptr) {
    ok &= expect(call->arg_size() == 1,
                 "double64 ZMM0 callsite did not pass exactly one argument");
    if (call->arg_size() == 1) {
      ok &= expect(call->getArgOperand(0)->getType()->isDoubleTy(),
                   "double64 ZMM0 callsite did not pass a double argument");
    }
  }
  ok &= expect(!hasRegisterReadInstruction(*callee, zmm),
               "double64 ZMM0 callee kept a register read");
  ok &= expect(!hasRegisterReadInstruction(*caller, zmm),
               "double64 ZMM0 caller kept a register read");
  return ok && verifyOk(module,
                        "module failed verifier after double64 ZMM0 param test");
}

// 逃逸帧 soundness：把 ptrtoint(frame + 48) 作为 store value 写进 frame+32，
// 再经该槽加载回来的地址读 frame+64。帧地址作为存储值逃逸后，frame+64 上
// 的 RDX.entry 保存不能被 eraseDeadNativeFrameSaves 当死保存删掉。
bool testEscapedFrameViaStoredPointerValueKeepsArgumentSaves() {
  llvm::LLVMContext context;
  llvm::Module module("interface-frame-stored-pointer-escape", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "stored_pointer_escape_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  // store frame+32 与 reload 之间的不透明调用阻止 InstCombine 把 load 前向
  // 折叠成 ptrtoint，保证“帧地址作为 store value 写进内存”真的存在。
  llvm::Function *clobber = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "stored_pointer_escape_clobber", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "escaped_frame_stored_pointer", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  auto *frameType = llvm::ArrayType::get(i8Type, 80);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot64 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 64), "rdx.save.slot");
  builder.CreateStore(loadRegister(builder, rdx, "RDX", "rdx.entry"), slot64);
  llvm::Value *slot48 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 48), "pointer.slot");
  llvm::Value *storedAddress =
      builder.CreatePtrToInt(slot48, i64Type, "frame.pointer.value");
  llvm::Value *slot32 = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 32),
      "pointer.save.slot");
  builder.CreateStore(storedAddress, slot32);
  builder.CreateCall(clobber);
  llvm::Value *loadedAddress =
      builder.CreateLoad(i64Type, slot32, "frame.pointer.reload");
  llvm::Value *slot64Address = builder.CreateAdd(
      loadedAddress, llvm::ConstantInt::get(i64Type, 16),
      "frame.pointer.plus");
  llvm::Value *reloaded =
      builder.CreateLoad(i64Type,
                         builder.CreateIntToPtr(slot64Address, ptrType),
                         "rdx.reloaded");
  builder.CreateStore(reloaded, sink);
  builder.CreateRetVoid();

  // 按 frame 常量偏移找 store：接口重建可能重建/简化函数体，不能只靠旧
  // 指令指针。
  auto storeAtFrameOffset =
      [](llvm::Function &fn, uint64_t wanted) -> const llvm::StoreInst * {
    for (const llvm::Instruction &inst : llvm::instructions(fn)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
          store->getPointerOperand());
      if (gep == nullptr || gep->getNumOperands() < 2) {
        continue;
      }
      const auto *base =
          llvm::dyn_cast<llvm::AllocaInst>(gep->getPointerOperand());
      if (base == nullptr || !base->hasName() ||
          !base->getName().starts_with("notdec_stack.native")) {
        continue;
      }
      const auto *index =
          llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
      if (index != nullptr && index->getZExtValue() == wanted) {
        return store;
      }
    }
    return nullptr;
  };

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("escaped_frame_stored_pointer");
  bool ok = expect(function != nullptr, "escaped frame function is missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(storeAtFrameOffset(*function, 64) != nullptr,
               "RDX entry save into frame+64 was not built");

  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  function = module.getFunction("escaped_frame_stored_pointer");
  ok &= expect(function != nullptr,
               "escaped frame function disappeared after rewrite");
  ok &= expect(function != nullptr &&
                   storeAtFrameOffset(*function, 64) != nullptr,
               "argument save on a pointer-escaped frame was deleted");
  return ok && verifyOk(
                   module,
                   "module failed verifier after stored pointer frame escape");
}

// rewriteInternalCalls() 跑在 rewriteBodies() 之前：void() 内部 callee 体内尚未
// 擦除的 entry/call_out 边界节点曾经被 functionReferencesGlobal 当成真实
// 引用，导致调用点 call_in(@RAX) 被保留，随后 rewriteBody 物化出死的
// partial_write(@RAX)。EntryObserved(RAX)==0 时 buildEntryValue 只会填 0，
// 这些边界不能阻止调用点证据被丢弃。
bool testVoidInternalCalleeDropsUnusedBoundaryCallInBeforeBodyRewrite() {
  llvm::LLVMContext context;
  llvm::Module module("interface-void-unobserved-boundary-callin", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  for (llvm::StringRef name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
    createRegisterGlobal(module, name.str());
  }

  llvm::Function *dcgettext = llvm::Function::Create(
      llvm::FunctionType::get(ptrType, {ptrType, ptrType, i32Type}, false),
      llvm::GlobalValue::ExternalLinkage, "dcgettext", module);
  // caller 必须排在 callee 前面：rewriteInternalCalls() 按模块顺序处理，
  // 先处理 caller 的调用点，callee 体内尚未擦除的 entry/call_out 边界才会
  // 被 functionReferencesGlobal 看到（这正是要覆盖的时序）。
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "void_internal_caller",
      module);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "void_internal_unobserved_rax", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateCall(
        dcgettext, {llvm::ConstantPointerNull::get(ptrType),
                    llvm::ConstantPointerNull::get(ptrType),
                    llvm::ConstantInt::get(i32Type, 0)});
    builder.CreateRetVoid();
  }
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, rax,
                  llvm::ConstantInt::get(i64Type, 0x12345678), "RAX");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("void_internal_unobserved_rax");
  caller = module.getFunction("void_internal_caller");
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "void internal boundary functions are missing");
  if (!ok) {
    return false;
  }

  // local SSA 会把 dcgettext 的固定输入槽也写成 callee 的 call_in，从而给
  // 这个 void() 加出 RDI/RSI/RDX 形参，绕开 newIt == NewFunctions.end()
  // 的分支。这里只保留目标形态：入口 RAX 的 entry/call_out 残留边界，其余
  // 边界证据擦掉，让 callee 的接口仍是 void()。
  std::vector<llvm::CallInst *> eraseBoundaries;
  for (llvm::Instruction &inst : llvm::instructions(*callee)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (!info) {
      continue;
    }
    bool keep = info->Global == rax &&
                (info->Kind ==
                     notdec::bin2llvm::NativeRegisterBoundaryKind::Entry ||
                 info->Kind ==
                     notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut);
    if (!keep) {
      eraseBoundaries.push_back(call);
    }
  }
  for (llvm::CallInst *call : eraseBoundaries) {
    call->eraseFromParent();
  }
  // caller 的 exit(@RAX) 会让根函数把 RAX 当返回值观察，从而把 callee 也
  // 拉成 i64 返回。这个测试只保留调用前的 call_in(@RAX) 证据，其余边界全
  // 擦掉，让两边的接口都保持 void()。
  std::vector<llvm::CallInst *> eraseCallerBoundaries;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr &&
        notdec::bin2llvm::parseNativeRegisterBoundary(*call).has_value()) {
      eraseCallerBoundaries.push_back(call);
    }
  }
  for (llvm::CallInst *call : eraseCallerBoundaries) {
    call->eraseFromParent();
  }
  // caller 是根函数；Phase 2 会为根函数注入 ABI 返回槽的出口活跃性。这里
  // 的 RAX 写只是调用前的实参准备，不是返回值，覆盖成“从未定义”以避免
  // caller 被改成 i64 返回而绕开 void() callee 的 internalActiveShape 分支。
  overrideRegisterSummaryMasks(*caller, "RAX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));

  auto findBoundary = [](llvm::Function &function,
                         notdec::bin2llvm::NativeRegisterBoundaryKind kind,
                         llvm::GlobalVariable *global) -> llvm::CallInst * {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (info && info->Kind == kind && info->Global == global) {
        return call;
      }
    }
    return nullptr;
  };
  auto findCallTo = [](llvm::Function &function,
                       llvm::Function *target) -> llvm::CallInst * {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == target) {
        return call;
      }
    }
    return nullptr;
  };

  // local SSA 生成/保留了 entry(@RAX) 与 dcgettext 之后的 call_out(@RAX)；
  // 这里保证两者都存在，以便直接覆盖 body rewrite 前的残留边界形态。
  llvm::CallInst *entry = findBoundary(
      *callee, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rax);
  if (entry == nullptr) {
    llvm::IRBuilder<> builder(&*callee->getEntryBlock().getFirstInsertionPt());
    entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rax,
        i64Type, 64, 0, nullptr, "RAX.entry.unobserved");
  }
  llvm::CallInst *externalCall = findCallTo(*callee, dcgettext);
  ok &= expect(externalCall != nullptr,
               "void internal callee does not call dcgettext");
  llvm::CallInst *callOut = findBoundary(
      *callee, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax);
  if (callOut == nullptr && externalCall != nullptr) {
    uint64_t callsiteId =
        notdec::bin2llvm::getNativeRegisterCallsiteId(*externalCall);
    if (callsiteId == 0) {
      callsiteId = 0x33;
      notdec::bin2llvm::setNativeRegisterCallsiteId(*externalCall, callsiteId);
    }
    llvm::IRBuilder<> builder(externalCall->getNextNode());
    callOut = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64Type, 64, 0, entry, "RAX.call_out.unobserved", callsiteId);
  }
  ok &= expect(callOut != nullptr,
               "void internal callee has no unobserved call_out(@RAX)");

  // caller 在写 RAX 后调用 void() callee。若 local SSA 没有为它建实参通道，
  // 手工补上同样的 call_in(@RAX) 证据，确保测试覆盖“调用点证据已存在但
  // callee 的入口观察位为零”的关键形态。
  llvm::CallInst *calleeCall = findCallTo(*caller, callee);
  ok &= expect(calleeCall != nullptr,
               "caller does not call the void internal callee");
  llvm::CallInst *callIn = findBoundary(
      *caller, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rax);
  if (callIn == nullptr && calleeCall != nullptr) {
    uint64_t callsiteId =
        notdec::bin2llvm::getNativeRegisterCallsiteId(*calleeCall);
    if (callsiteId == 0) {
      callsiteId = 0x44;
      notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, callsiteId);
    }
    llvm::IRBuilder<> builder(calleeCall);
    callIn = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rax,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0x12345678),
        "RAX.call_in", callsiteId);
  }
  ok &= expect(callIn != nullptr,
               "caller has no call_in(@RAX) evidence before the void call");
  if (!ok) {
    return false;
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("void_internal_unobserved_rax");
  caller = module.getFunction("void_internal_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "void internal functions disappeared after rewrite");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isVoidTy() &&
                     callee->getFunctionType()->getNumParams() == 0,
                 "EntryObserved==0 still produced a typed RAX parameter");
  }
  if (caller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
        std::optional<notdec::bin2llvm::NativeRegisterPartialWriteInfo>
            partial =
                notdec::bin2llvm::parseNativeRegisterPartialWrite(*call);
        if (partial && partial->Global == rax) {
          ok &= expect(false,
                       "unused call_in(@RAX) materialized partial_write(@RAX)");
        }
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand()->stripPointerCasts() == rax) {
          ok &= expect(false,
                       "unused call_in(@RAX) materialized store to @RAX");
        }
      }
    }
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived the void internal call rewrite");
  return ok && verifyOk(
                   module,
                   "module failed verifier after void internal call_in drop");
}

// 无原型未知外部函数连续调用两次，每次 fstpt：调用后的 @ST0 读是真实
// long double 返回值，必须重建为 x86_fp80 返回；两次结果分别落进对应栈槽，
// 不能残留 @ST0/@ST1 寄存器读。
bool testX87UnknownExternalFstptReturnsFp80() {
  llvm::LLVMContext context;
  llvm::Module module("interface-x87-unknown-fstpt", context);
  attachTestAbi(module);
  llvm::Type *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::Type *fp80 = llvm::Type::getX86_FP80Ty(context);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  llvm::GlobalVariable *st1 =
      createRegisterGlobal(module, "ST1", i80, 0x1110, 10);
  auto *slot0 = new llvm::GlobalVariable(
      module, i80, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fstpt_slot0");
  auto *slot1 = new llvm::GlobalVariable(
      module, i80, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fstpt_slot1");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *unknownLd = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "unknown_ld", module);
  llvm::Function *pop = notdec::bin2llvm::getOrInsertNativeX87Intrinsic(
      module, "notdec.x87.pop", fp80, {}, false);
  llvm::Function *user = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "x87_two_unknown_calls", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", user));

  auto loadWindowShift = [&](llvm::GlobalVariable *reg, llvm::StringRef name) {
    llvm::LoadInst *load = builder.CreateLoad(i80, reg, name);
    load->setMetadata("notdec.x87.window.shift",
                      llvm::MDNode::get(context, {}));
    return load;
  };
  auto emitFstpt = [&](llvm::GlobalVariable *slot, llvm::StringRef suffix) {
    llvm::Value *returned = loadRegister(
        builder, st0, "ST0", ("st0." + suffix).str(), 10);
    builder.CreateStore(returned, slot);
    llvm::Value *shifted =
        loadWindowShift(st1, ("st1.shift." + suffix).str());
    storeRegister(builder, st0, shifted, "ST0", 10);
    llvm::Value *popped = builder.CreateCall(pop);
    llvm::Value *poppedBits = builder.CreateBitCast(
        popped, i80, ("pop." + suffix + ".bits").str());
    storeRegister(builder, st1, poppedBits, "ST1", 10);
  };

  // ST1 在第一次 fstpt 前先有本地定义，避免窗口搬移退化成入口寄存器读。
  storeRegister(builder, st1, llvm::ConstantInt::get(i80, 0), "ST1", 10);
  builder.CreateCall(unknownLd);
  emitFstpt(slot0, "first");
  builder.CreateCall(unknownLd);
  emitFstpt(slot1, "second");
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  unknownLd = module.getFunction("unknown_ld");
  user = module.getFunction("x87_two_unknown_calls");
  bool ok = expect(unknownLd != nullptr && user != nullptr,
                   "x87 fstpt functions disappeared after rewrite");
  if (!ok) {
    return false;
  }
  ok &= expect(unknownLd->getReturnType()->isX86_FP80Ty(),
               "unknown_ld was not rebuilt to return x86_fp80");
  ok &= expect(unknownLd->getFunctionType()->getNumParams() == 0,
               "unknown_ld gained unexpected parameters");

  std::vector<llvm::CallBase *> calls;
  for (llvm::Instruction &inst : llvm::instructions(*user)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == unknownLd) {
      calls.push_back(call);
    }
  }
  ok &= expect(calls.size() == 2,
               "x87 fstpt function does not keep two unknown_ld calls");
  if (calls.size() == 2) {
    ok &= expect(calls[0]->getType()->isX86_FP80Ty() &&
                     calls[1]->getType()->isX86_FP80Ty(),
                 "unknown_ld calls were not typed as x86_fp80 returns");
    const llvm::StoreInst *store0 = findStoreToGlobal(*user, slot0);
    const llvm::StoreInst *store1 = findStoreToGlobal(*user, slot1);
    ok &= expect(store0 != nullptr && store1 != nullptr,
                 "fstpt stack slot stores are missing");
    ok &= expect(store0 != nullptr &&
                     valueDerivedFromCall(store0->getValueOperand(), calls[0]),
                 "first fstpt slot did not receive the first call result");
    ok &= expect(store1 != nullptr &&
                     valueDerivedFromCall(store1->getValueOperand(), calls[1]),
                 "second fstpt slot did not receive the second call result");
  }
  ok &= expect(!functionHasRegisterRead(*user, st0),
               "x87 fstpt function kept an @ST0 register read");
  ok &= expect(!functionHasRegisterRead(*user, st1),
               "x87 fstpt function kept an @ST1 register read");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived x87 fstpt rewrite");
  return ok && verifyOk(module,
                        "module failed verifier after x87 fstpt rewrite");
}

// 内部 long double 返回链 caller -> mid -> leaf：leaf 写 ST0，mid 调 leaf
// 后把 ST0 返回给 caller，caller 读 ST0 存全局。mid/leaf 都必须重建为
// x86_fp80 返回，且不能有 ST0/ST1 形参或残留寄存器读。
bool testX87InternalLongDoubleReturnChain() {
  llvm::LLVMContext context;
  llvm::Module module("interface-x87-internal-long-double", context);
  attachTestAbi(module);
  llvm::Type *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  llvm::GlobalVariable *st1 =
      createRegisterGlobal(module, "ST1", i80, 0x1110, 10);
  auto *sink = new llvm::GlobalVariable(
      module, i80, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "long_double_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *leaf = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "long_double_leaf",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", leaf));
    storeRegister(builder, st0, llvm::ConstantInt::get(i80, 0x1234), "ST0",
                  10);
    builder.CreateRetVoid();
  }

  llvm::Function *mid = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "long_double_mid", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", mid));
    builder.CreateCall(leaf);
    llvm::Value *returned = loadRegister(builder, st0, "ST0", "leaf.ret", 10);
    storeRegister(builder, st0, returned, "ST0", 10);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "long_double_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(mid);
    llvm::Value *returned = loadRegister(builder, st0, "ST0", "mid.ret", 10);
    builder.CreateStore(returned, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  leaf = module.getFunction("long_double_leaf");
  mid = module.getFunction("long_double_mid");
  caller = module.getFunction("long_double_caller");
  bool ok = expect(leaf != nullptr && mid != nullptr && caller != nullptr,
                   "internal long double functions disappeared");
  if (!ok) {
    return false;
  }
  for (llvm::Function *function : {leaf, mid}) {
    ok &= expect(function->getReturnType()->isX86_FP80Ty(),
                 "internal long double function did not return x86_fp80");
    ok &= expect(function->arg_size() == 0,
                 "internal long double function grew ST0/ST1 parameters");
    ok &= expect(!functionHasRegisterRead(*function, st0),
                 "internal long double function kept an @ST0 register read");
    ok &= expect(!functionHasRegisterRead(*function, st1),
                 "internal long double function kept an @ST1 register read");
  }
  const llvm::CallBase *leafCall = findCallTo(*mid, "long_double_leaf");
  ok &= expect(leafCall != nullptr && leafCall->getType()->isX86_FP80Ty(),
               "mid does not consume leaf's x86_fp80 return");
  const llvm::CallBase *midCall = findCallTo(*caller, "long_double_mid");
  ok &= expect(midCall != nullptr && midCall->getType()->isX86_FP80Ty(),
               "caller does not consume mid's x86_fp80 return");
  const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
  ok &= expect(sinkStore != nullptr && midCall != nullptr &&
                   valueDerivedFromCall(sinkStore->getValueOperand(), midCall),
               "caller did not store mid's long double return");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived internal long double rewrite");
  return ok && verifyOk(
                   module,
                   "module failed verifier after internal long double chain");
}

// 未观察的 ST0.call_out 只经 x87 窗口搬移进入 notdec.x87.push：外部函数
// 不能因此获得 ST0 返回，也不能生成 ST0.clobber_read（@ST0 load）。
bool testX87UnobservedCallOutThroughPushStaysZero() {
  llvm::LLVMContext context;
  llvm::Module module("interface-x87-unobserved-push", context);
  attachTestAbi(module);
  llvm::Type *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::Type *fp80 = llvm::Type::getX86_FP80Ty(context);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  llvm::GlobalVariable *st1 =
      createRegisterGlobal(module, "ST1", i80, 0x1110, 10);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "unknown_no_fp", module);
  llvm::Function *push = notdec::bin2llvm::getOrInsertNativeX87Intrinsic(
      module, "notdec.x87.push", llvm::Type::getVoidTy(context), {fp80},
      false);
  llvm::Function *user = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "x87_push_only_user",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", user));

  auto loadWindowShift = [&](llvm::GlobalVariable *reg, llvm::StringRef name) {
    llvm::LoadInst *load = builder.CreateLoad(i80, reg, name);
    load->setMetadata("notdec.x87.window.shift",
                      llvm::MDNode::get(context, {}));
    return load;
  };

  builder.CreateCall(external);
  llvm::Value *st0Value = loadWindowShift(st0, "pushed.st0");
  storeRegister(builder, st1, st0Value, "ST1", 10);
  llvm::Value *pushValue = loadWindowShift(st1, "pushed.st1");
  builder.CreateCall(
      push, {builder.CreateBitCast(pushValue, fp80, "pushed.fp80")});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  external = module.getFunction("unknown_no_fp");
  user = module.getFunction("x87_push_only_user");
  bool ok = expect(external != nullptr && user != nullptr,
                   "x87 push-only functions disappeared");
  if (!ok) {
    return false;
  }
  ok &= expect(external->getReturnType()->isVoidTy(),
               "unobserved ST0 call_out gave unknown_no_fp an ST0 return");
  const llvm::CallBase *externalCall = findCallTo(*user, "unknown_no_fp");
  ok &= expect(externalCall != nullptr && externalCall->getType()->isVoidTy(),
               "unobserved ST0 call_out typed the external call result");
  ok &= expect(!functionHasRegisterRead(*user, st0),
               "unobserved ST0 call_out produced an @ST0 clobber_read");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived x87 push-only rewrite");
  return ok && verifyOk(module,
                        "module failed verifier after x87 push-only rewrite");
}

bool testVoidInternalCalleeBeforeCallerDropsClobberCallIn() {
  llvm::LLVMContext context;
  llvm::Module module("interface-void-callee-before-caller", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  for (llvm::StringRef name : {"RDI", "RSI", "RDX", "R8", "R9"}) {
    createRegisterGlobal(module, name.str());
  }

  llvm::Function *dcgettext = llvm::Function::Create(
      llvm::FunctionType::get(ptrType, {ptrType, ptrType, i32Type}, false),
      llvm::GlobalValue::ExternalLinkage, "dcgettext", module);

  // callee 必须先于 caller 出现在模块里：rewriteInternalCalls() 按模块顺序
  // 先改写 callee 的 dcgettext 调用，再处理 caller 对 callee 的调用。
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "void_internal_rcx_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateCall(
        dcgettext, {llvm::ConstantPointerNull::get(ptrType),
                    llvm::ConstantPointerNull::get(ptrType),
                    llvm::ConstantInt::get(i32Type, 0)});
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "void_internal_rcx_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(
        dcgettext, {llvm::ConstantPointerNull::get(ptrType),
                    llvm::ConstantPointerNull::get(ptrType),
                    llvm::ConstantInt::get(i32Type, 0)});
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("void_internal_rcx_callee");
  caller = module.getFunction("void_internal_rcx_caller");
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "void internal RCX functions are missing");
  if (!ok) {
    return false;
  }

  auto findBoundary = [](llvm::Function &function,
                         notdec::bin2llvm::NativeRegisterBoundaryKind kind,
                         llvm::GlobalVariable *global) -> llvm::CallInst * {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (info && info->Kind == kind && info->Global == global) {
        return call;
      }
    }
    return nullptr;
  };
  auto findCallTo = [](llvm::Function &function,
                       llvm::Function *target) -> llvm::CallInst * {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == target) {
        return call;
      }
    }
    return nullptr;
  };
  auto eraseBoundaryNodesExcept = [](llvm::Function &function, auto keep) {
    std::vector<llvm::CallInst *> nodes;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr &&
          notdec::bin2llvm::parseNativeRegisterBoundary(*call).has_value() &&
          !keep(call)) {
        nodes.push_back(call);
      }
    }
    for (llvm::CallInst *node : nodes) {
      if (!node->use_empty()) {
        llvm::Value *replacement = nullptr;
        if (std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
                notdec::bin2llvm::parseNativeRegisterBoundary(*node)) {
          replacement = info->Value;
        }
        if (replacement == nullptr ||
            replacement->getType() != node->getType()) {
          replacement = llvm::Constant::getNullValue(node->getType());
        }
        node->replaceAllUsesWith(replacement);
      }
      node->eraseFromParent();
    }
  };

  // 只保留 callee 调用 dcgettext 之后的 call_out(@RCX)，其余边界擦掉，确保
  // callee 的接口仍是 void()，从而走 internalActiveShape 分支。
  eraseBoundaryNodesExcept(*callee, [&](llvm::CallInst *call) {
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    return info &&
           info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut &&
           info->Global == rcx;
  });
  llvm::CallInst *calleeExternal = findCallTo(*callee, dcgettext);
  ok &= expect(calleeExternal != nullptr,
               "void internal RCX callee does not call dcgettext");
  llvm::CallInst *calleeCallOut =
      findBoundary(*callee,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rcx);
  if (calleeCallOut == nullptr && calleeExternal != nullptr) {
    uint64_t callsiteId =
        notdec::bin2llvm::getNativeRegisterCallsiteId(*calleeExternal);
    if (callsiteId == 0) {
      callsiteId = 0x33;
      notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeExternal,
                                                    callsiteId);
    }
    llvm::IRBuilder<> builder(calleeExternal->getNextNode());
    calleeCallOut = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rcx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0x5a5a),
        "RCX.call_out.unobserved", callsiteId);
  }
  ok &= expect(calleeCallOut != nullptr,
               "void internal RCX callee has no call_out(@RCX)");

  // caller：擦掉 local SSA 生成的其它边界，手工补一条 dcgettext 后的
  // call_out(@RCX)，并把它仅喂给 callee 调用前的 call_in(@RCX)。
  eraseBoundaryNodesExcept(*caller, [](llvm::CallInst *) { return false; });
  llvm::CallInst *callerExternal = findCallTo(*caller, dcgettext);
  ok &= expect(callerExternal != nullptr,
               "void internal RCX caller does not call dcgettext");
  llvm::CallInst *calleeCall = findCallTo(*caller, callee);
  ok &= expect(calleeCall != nullptr,
               "caller does not call the void internal RCX callee");
  if (!ok) {
    return false;
  }
  uint64_t externalId =
      notdec::bin2llvm::getNativeRegisterCallsiteId(*callerExternal);
  if (externalId == 0) {
    externalId = 0x34;
    notdec::bin2llvm::setNativeRegisterCallsiteId(*callerExternal,
                                                  externalId);
  }
  llvm::IRBuilder<> callOutBuilder(callerExternal->getNextNode());
  llvm::CallInst *callerCallOut =
      notdec::bin2llvm::createNativeRegisterBoundary(
          callOutBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut,
          rcx, i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0x12345678),
          "RCX.call_out.caller", externalId);
  uint64_t calleeCallsiteId =
      notdec::bin2llvm::getNativeRegisterCallsiteId(*calleeCall);
  if (calleeCallsiteId == 0) {
    calleeCallsiteId = 0x44;
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall,
                                                  calleeCallsiteId);
  }
  llvm::IRBuilder<> callInBuilder(calleeCall);
  (void)notdec::bin2llvm::createNativeRegisterBoundary(
      callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
      i64Type, 64, 0, callerCallOut, "RCX.call_in", calleeCallsiteId);

  // 固定接口形态：callee 没有入口 @RCX 观察位，保持 void()。
  overrideRegisterSummaryMasks(*callee, "RCX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*caller, "RAX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("void_internal_rcx_callee");
  caller = module.getFunction("void_internal_rcx_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "void internal RCX functions disappeared after rewrite");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isVoidTy() &&
                     callee->getFunctionType()->getNumParams() == 0,
                 "void internal RCX callee was unexpectedly retyped");
  }
  if (caller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
        if (std::optional<notdec::bin2llvm::NativeRegisterPartialWriteInfo>
                partial =
                    notdec::bin2llvm::parseNativeRegisterPartialWrite(*call);
            partial && partial->Global == rcx) {
          ok &= expect(false,
                       "clobber-derived call_in materialized partial_write(@RCX)");
        }
        if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
                partial =
                    notdec::bin2llvm::parseNativeRegisterPartialRead(*call);
            partial && partial->Global == rcx) {
          ok &= expect(false,
                       "clobber-derived call_in materialized partial_read(@RCX)");
        }
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand()->stripPointerCasts() == rcx) {
          ok &= expect(false,
                       "clobber-derived call_in materialized store to @RCX");
        }
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getPointerOperand()->stripPointerCasts() == rcx) {
          ok &= expect(false,
                       "clobber-derived call_in left a load from @RCX");
        }
      }
    }
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived the callee-before-caller rewrite");
  return ok && verifyOk(
                   module,
                   "module failed verifier after callee-before-caller "
                   "clobber call_in test");
}

// 反向保护：callee 体内有真实的非边界 load @RCX 时，caller 的 call_in(@RCX)
// 仍是实参通道，必须保留并物化成调用前 store。
bool testVoidInternalCalleeWithRawRegisterLoadKeepsCallIn() {
  llvm::LLVMContext context;
  llvm::Module module("interface-void-callee-raw-rcx-load", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  for (llvm::StringRef name : {"RDI", "RSI", "RDX", "R8", "R9"}) {
    createRegisterGlobal(module, name.str());
  }
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "raw_rcx_sink");

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "void_internal_raw_rcx_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "void_internal_raw_rcx_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  callee = module.getFunction("void_internal_raw_rcx_callee");
  caller = module.getFunction("void_internal_raw_rcx_caller");
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "void internal raw RCX functions are missing");
  if (!ok) {
    return false;
  }

  auto findCallTo = [](llvm::Function &function,
                       llvm::Function *target) -> llvm::CallInst * {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == target) {
        return call;
      }
    }
    return nullptr;
  };
  auto eraseBoundaryNodes = [](llvm::Function &function) {
    std::vector<llvm::CallInst *> nodes;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr &&
          notdec::bin2llvm::parseNativeRegisterBoundary(*call).has_value()) {
        nodes.push_back(call);
      }
    }
    for (llvm::CallInst *node : nodes) {
      if (!node->use_empty()) {
        llvm::Value *replacement = nullptr;
        if (std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
                notdec::bin2llvm::parseNativeRegisterBoundary(*node)) {
          replacement = info->Value;
        }
        if (replacement == nullptr ||
            replacement->getType() != node->getType()) {
          replacement = llvm::Constant::getNullValue(node->getType());
        }
        node->replaceAllUsesWith(replacement);
      }
      node->eraseFromParent();
    }
  };

  // callee 保持 void()：先擦掉 local SSA 的边界，再手工放入原始 load @RCX。
  // 这条读发生在本地 store 之后，不是入口读；收集器仍必须把它视为 callee
  // 对 @RCX 的真实引用。
  eraseBoundaryNodes(*callee);
  llvm::BasicBlock &calleeEntry = callee->getEntryBlock();
  llvm::IRBuilder<> calleeBuilder(calleeEntry.getTerminator());
  storeRegister(calleeBuilder, rcx, llvm::ConstantInt::get(i64Type, 7), "RCX");
  llvm::LoadInst *rawLoad =
      calleeBuilder.CreateLoad(i64Type, rcx, "raw_rcx_load");
  calleeBuilder.CreateStore(rawLoad, sink);

  // caller 只手工补 call_in(@RCX)，不预置任何 store；若 call_in 被误丢，
  // 最终 IR 里就不会出现对 @RCX 的写回。
  eraseBoundaryNodes(*caller);
  llvm::CallInst *calleeCall = findCallTo(*caller, callee);
  ok &= expect(calleeCall != nullptr,
               "caller does not call the raw-load callee");
  if (!ok) {
    return false;
  }
  uint64_t callsiteId =
      notdec::bin2llvm::getNativeRegisterCallsiteId(*calleeCall);
  if (callsiteId == 0) {
    callsiteId = 0x55;
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, callsiteId);
  }
  llvm::IRBuilder<> callInBuilder(calleeCall);
  (void)notdec::bin2llvm::createNativeRegisterBoundary(
      callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
      i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0x12345678),
      "RCX.call_in", callsiteId);

  // 固定 callee 仍为 void()，让调用点走 internalActiveShape 分支。
  overrideRegisterSummaryMasks(*callee, "RCX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*caller, "RAX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("void_internal_raw_rcx_callee");
  caller = module.getFunction("void_internal_raw_rcx_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "void internal raw RCX functions disappeared after rewrite");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isVoidTy() &&
                     callee->getFunctionType()->getNumParams() == 0,
                 "raw-load callee was unexpectedly retyped");
  }
  if (caller != nullptr) {
    bool hasStore = false;
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store != nullptr &&
          store->getPointerOperand()->stripPointerCasts() == rcx) {
        hasStore = true;
      }
    }
    ok &= expect(hasStore,
                 "call_in(@RCX) was dropped despite callee's raw load @RCX");
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived the raw-load call_in rewrite");
  return ok && verifyOk(
                   module,
                   "module failed verifier after raw-load call_in retention "
                   "test");
}

bool valueGraphContainsValue(const llvm::Value *value,
                             const llvm::Value *target) {
  llvm::SmallVector<const llvm::Value *, 16> worklist{value};
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    const llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (current == target) {
      return true;
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(current)) {
      for (const llvm::Value *operand : inst->operand_values()) {
        worklist.push_back(operand);
      }
    }
  }
  return false;
}

bool valueGraphContainsNamedAlloca(const llvm::Value *value,
                                     llvm::StringRef prefix) {
  llvm::SmallVector<const llvm::Value *, 16> worklist{value};
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    const llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(current)) {
      if (alloca->hasName() && alloca->getName().starts_with(prefix)) {
        return true;
      }
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(current)) {
      for (const llvm::Value *operand : inst->operand_values()) {
        worklist.push_back(operand);
      }
    }
  }
  return false;
}

llvm::Value *addressChainBase(llvm::Value *value) {
  llvm::Value *current = value;
  for (unsigned depth = 0; depth < 16 && current != nullptr; ++depth) {
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(current)) {
      current = gep->getPointerOperand();
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(current)) {
      current = cast->getOperand(0);
      continue;
    }
    break;
  }
  return current;
}

bool moduleHasCallsiteSpRemnant(llvm::Module &module) {
  for (llvm::Function &function : module) {
    if (function.getName().starts_with("notdec.register.callsite_sp.")) {
      return true;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName().starts_with(
              "notdec.register.callsite_sp.")) {
        return true;
      }
    }
  }
  return false;
}

// RC-1 正例：callee 接收 stack+8/stack+16，并把 &slot16 (entry+16) 经
// RSI 传给内部 mutate，随后读 [entry+16] 写 sink。地址逃逸必须
// 改到入口连续局部缓冲 stack_params.local，后续 load 读同一缓冲（不能
// 读未更新的过期入口形参）。
bool testAddressTakenStackParamRewritesToUnifiedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("interface-address-taken-stack-param", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink8 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "addr_taken_sink8");
  auto *sink16 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "addr_taken_sink16");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  // mutate 按提升模型建模：内部函数通过入口寄存器 RSI 接收地址并写穿透。
  llvm::Function *mutate = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mutate", module);
  llvm::BasicBlock *mutateEntry =
      llvm::BasicBlock::Create(context, "entry", mutate);
  llvm::IRBuilder<> mutateBuilder(mutateEntry);
  llvm::Value *mutateRsi =
      loadRegister(mutateBuilder, rsi, "RSI", "RSI.entry");
  mutateBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x3333),
      mutateBuilder.CreateIntToPtr(mutateRsi, ptrType));
  mutateBuilder.CreateRetVoid();

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "addr_taken_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *ptr8 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                              "stack8.address"),
      ptrType);
  llvm::Value *value8 =
      calleeBuilder.CreateLoad(i64Type, ptr8, "stack8.load");
  calleeBuilder.CreateStore(value8, sink8);
  llvm::Value *addr16 = calleeBuilder.CreateAdd(
      calleeRsp, llvm::ConstantInt::get(i64Type, 16), "stack16.address");
  llvm::Value *ptr16 =
      calleeBuilder.CreateIntToPtr(addr16, ptrType, "stack16.ptr");
  storeRegister(calleeBuilder, rsi, addr16, "RSI");
  calleeBuilder.CreateCall(mutate->getFunctionType(), mutate, {});
  llvm::Value *value16 =
      calleeBuilder.CreateLoad(i64Type, ptr16, "stack16.load");
  calleeBuilder.CreateStore(value16, sink16);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "addr_taken_caller",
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
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x1111),
      callerBuilder.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, 16)));
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x2222),
      callerBuilder.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, 24)));
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "address-taken test left boundary nodes");
  callee = module.getFunction("addr_taken_callee");
  ok &= expect(callee != nullptr, "address-taken callee is missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 2,
                 "address-taken callee did not keep both stack params");
    if (callee->arg_size() == 2) {
      ok &= expect(callee->getArg(0)->getName() == "stack+8.arg" &&
                       callee->getArg(1)->getName() == "stack+16.arg",
                   "address-taken stack param names are wrong");
    }
    ok &= expect(hasNamedAlloca(*callee, "stack_params.local"),
                 "address-taken escape did not create stack_params.local");
    llvm::CallBase *mutateCall = findCallTo(*callee, "mutate");
    ok &= expect(mutateCall != nullptr && mutateCall->arg_size() == 1,
                 "mutate call is missing in address-taken callee");
    if (mutateCall != nullptr && mutateCall->arg_size() == 1) {
      llvm::Value *base =
          addressChainBase(mutateCall->getArgOperand(0));
      ok &= expect(base != nullptr && llvm::isa<llvm::AllocaInst>(base) &&
                       base->getName().starts_with("stack_params.local"),
                   "mutate arg does not point into stack_params.local");
    }
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*callee, sink16);
    ok &= expect(sinkStore != nullptr &&
                     valueGraphContainsNamedAlloca(
                         sinkStore->getValueOperand(), "stack_params.local"),
                 "post-mutate load does not read stack_params.local");
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "address-taken test kept a %RSP.entry load");
  return ok && verifyOk(module,
                        "module failed verifier after address-taken test");
}

// RC-1 负例：越界取地址（entry+40）落在所有栈形参槽之外，绝不能被误改写
// 到 stack_params.local 的越界偏移；统一缓冲不触发。
bool testOutOfRangeStackParamEscapeIsNotRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("interface-out-of-range-stack-escape", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink8 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "out_of_range_sink8");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *mutate = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mutate", module);
  llvm::BasicBlock *mutateEntry =
      llvm::BasicBlock::Create(context, "entry", mutate);
  llvm::IRBuilder<> mutateBuilder(mutateEntry);
  llvm::Value *mutateRsi =
      loadRegister(mutateBuilder, rsi, "RSI", "RSI.entry");
  mutateBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x3333),
      mutateBuilder.CreateIntToPtr(mutateRsi, ptrType));
  mutateBuilder.CreateRetVoid();

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "out_of_range_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *ptr8 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                              "stack8.address"),
      ptrType);
  llvm::Value *value8 =
      calleeBuilder.CreateLoad(i64Type, ptr8, "stack8.load");
  calleeBuilder.CreateStore(value8, sink8);
  llvm::Value *addr40 = calleeBuilder.CreateAdd(
      calleeRsp, llvm::ConstantInt::get(i64Type, 40),
      "out.of.range.address");
  storeRegister(calleeBuilder, rsi, addr40, "RSI");
  calleeBuilder.CreateCall(mutate->getFunctionType(), mutate, {});
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "out_of_range_caller",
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
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 7),
      callerBuilder.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, 8)));
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "out-of-range escape test left boundary nodes");
  callee = module.getFunction("out_of_range_callee");
  ok &= expect(callee != nullptr, "out-of-range callee is missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getName() == "stack+8.arg",
                 "out-of-range test did not keep the single stack param");
    ok &= expect(!hasNamedAlloca(*callee, "stack_params.local"),
                 "out-of-range escape wrongly created stack_params.local");
    llvm::CallBase *mutateCall = findCallTo(*callee, "mutate");
    ok &= expect(mutateCall != nullptr && mutateCall->arg_size() == 1,
                 "out-of-range mutate call is missing");
    if (mutateCall != nullptr && mutateCall->arg_size() == 1) {
      llvm::Value *base =
          addressChainBase(mutateCall->getArgOperand(0));
      ok &= expect(!(base != nullptr &&
                     llvm::isa<llvm::AllocaInst>(base) &&
                     base->getName().starts_with("stack_params.local")),
                   "out-of-range escape was rewritten into stack_params.local");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after out-of-range test");
}

// RC-2 正例：x86_fp80 槽 [8,18) 与 i64 槽 [16,24) 部分重叠，必须合并为
// 单个 i128 stack+8.arg；fp80 store 与两条 i64 load 共享同一入口形参
// 的本地承载（简化折叠后的值也必须派生自该形参/本地槽）。
bool testPartiallyOverlappingFp80AndI64StackParamMerges() {
  llvm::LLVMContext context;
  llvm::Module module("interface-partial-overlap-fp80", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *fp80Type = llvm::Type::getX86_FP80Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *fpSink = new llvm::GlobalVariable(
      module, fp80Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_fp_sink");
  auto *lowSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_low_sink");
  auto *highSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_high_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "partial_overlap_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *ptr8 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                              "stack8.address"),
      ptrType);
  llvm::Value *fpValue =
      calleeBuilder.CreateLoad(fp80Type, ptr8, "stack.fp.load");
  calleeBuilder.CreateStore(fpValue, fpSink);
  calleeBuilder.CreateStore(fpValue, ptr8);
  llvm::Value *low =
      calleeBuilder.CreateLoad(i64Type, ptr8, "stack.low.load");
  calleeBuilder.CreateStore(low, lowSink);
  llvm::Value *ptr16 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 16),
                              "stack16.address"),
      ptrType);
  llvm::Value *high =
      calleeBuilder.CreateLoad(i64Type, ptr16, "stack.high.load");
  calleeBuilder.CreateStore(high, highSink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "partial_overlap_caller",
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
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x0123456789abcdefULL),
      callerBuilder.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, 16)));
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0xfedcba9876543210ULL),
      callerBuilder.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, 24)));
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial-overlap test left boundary nodes");
  callee = module.getFunction("partial_overlap_callee");
  ok &= expect(callee != nullptr, "partial-overlap callee is missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1,
                 "partially overlapping slots were not merged into one param");
    if (callee->arg_size() == 1) {
      ok &= expect(callee->getArg(0)->getType()->isIntegerTy(128) &&
                       callee->getArg(0)->getName() == "stack+8.arg",
                   "merged param is not i128 stack+8.arg");
      llvm::Value *arg = callee->getArg(0);
      auto derivedFromMerged = [&](llvm::GlobalVariable *sink) -> bool {
        const llvm::StoreInst *store = findStoreToGlobal(*callee, sink);
        return store != nullptr &&
               (valueGraphContainsValue(store->getValueOperand(), arg) ||
                valueGraphContainsNamedAlloca(store->getValueOperand(),
                                              "stack+8.local"));
      };
      ok &= expect(derivedFromMerged(fpSink),
                   "fp80 load is not derived from the merged param/local");
      ok &= expect(derivedFromMerged(lowSink),
                   "low i64 load is not derived from the merged param/local");
      ok &= expect(derivedFromMerged(highSink),
                   "high i64 load is not derived from the merged param/local");
    }
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "partial-overlap test kept a %RSP.entry load");
  return ok && verifyOk(module,
                        "module failed verifier after partial-overlap test");
}

// RC-3 正例：caller 含 notdec_stack.native 且 frame+0 存无关常量 999；
// 动态 sub %RSP,%dyn 后两次 push（0xaaa/0xbbb）再调用内部 callee。必须
// 经 callsite_sp 锚点恢复两个栈形参，绝不误传 frame+0 的 999。
bool testDynamicSpCallsiteRecoversStackArgsWithoutFrameZeroFallback() {
  llvm::LLVMContext context;
  llvm::Module module("interface-dynamic-sp-callsite", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *dynAmount = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dyn_sp_amount");
  auto *sinkA = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dynamic_sp_sink_a");
  auto *sinkB = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dynamic_sp_sink_b");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dynamic_sp_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *calleePtr8 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                              "stack8.address"),
      ptrType);
  calleeBuilder.CreateStore(
      calleeBuilder.CreateLoad(i64Type, calleePtr8, "stack8.load"), sinkA);
  llvm::Value *calleePtr16 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 16),
                              "stack16.address"),
      ptrType);
  calleeBuilder.CreateStore(
      calleeBuilder.CreateLoad(i64Type, calleePtr16, "stack16.load"), sinkB);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dynamic_sp_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::AllocaInst *frame = callerBuilder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  callerBuilder.CreateCall(keep, {frame});
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 999),
      callerBuilder.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, 0)));
  llvm::Value *callerRsp =
      loadRegister(callerBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *dyn = callerBuilder.CreateLoad(i64Type, dynAmount, "dyn.amount");
  llvm::Value *dynamicRsp = callerBuilder.CreateSub(
      callerRsp, dyn, "RSP.dynamic");
  storeRegister(callerBuilder, rsp, dynamicRsp, "RSP");
  llvm::Value *currentRsp =
      loadRegister(callerBuilder, rsp, "RSP", "RSP.current");
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0xaaa),
      callerBuilder.CreateIntToPtr(currentRsp, ptrType));
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0xbbb),
      callerBuilder.CreateIntToPtr(
          callerBuilder.CreateAdd(currentRsp,
                                  llvm::ConstantInt::get(i64Type, 8),
                                  "push.slot1.address"),
          ptrType));
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "dynamic SP test left boundary nodes");
  callee = module.getFunction("dynamic_sp_callee");
  caller = module.getFunction("dynamic_sp_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "dynamic SP functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 2 &&
                     callee->getArg(0)->getName() == "stack+8.arg" &&
                     callee->getArg(1)->getName() == "stack+16.arg",
                 "dynamic SP callee did not recover both stack params");
  }
  if (caller != nullptr) {
    const llvm::CallBase *call = findCallTo(*caller, "dynamic_sp_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "dynamic SP call did not get two stack args");
    if (call != nullptr && call->arg_size() == 2) {
      const auto *first =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      const auto *second =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
      ok &= expect(first != nullptr && first->getZExtValue() == 0xaaa,
                   "dynamic SP first arg is not the pushed 0xaaa");
      ok &= expect(second != nullptr && second->getZExtValue() == 0xbbb,
                   "dynamic SP second arg is not the pushed 0xbbb");
    }
  }
  ok &= expect(!moduleHasCallsiteSpRemnant(module),
               "dynamic SP test kept a callsite_sp remnant");
  // caller 的 push store 仍经 %RSP.entry 派生的动态 SP 写出（真实内存写
  // 保留），故只要求已恢复形参的 callee 不再有 @RSP 入口读。
  ok &= expect(callee != nullptr && !functionHasRegisterRead(*callee, rsp),
               "dynamic SP callee kept a %RSP.entry load");
  return ok && verifyOk(module,
                        "module failed verifier after dynamic SP test");
}

// RC-3 负例：动态 SP 下 push 后隔一条中间可分析调用再调目标 callee。
// 不得跨中间调用窃取旧 push 值，也不得回退到 frame+0 的 999；目标
// 栈形参因此被裁掉（callee 无栈实参）。
bool testDynamicSpCallsiteDoesNotStealAcrossInterveningCall() {
  llvm::LLVMContext context;
  llvm::Module module("interface-dynamic-sp-intervening", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *dynAmount = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dyn_sp_amount_guard");
  auto *sinkA = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dynamic_sp_guard_sink_a");
  auto *sinkB = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "dynamic_sp_guard_sink_b");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *middle = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dynamic_sp_middle",
      module);
  llvm::BasicBlock *middleEntry =
      llvm::BasicBlock::Create(context, "entry", middle);
  llvm::IRBuilder<> middleBuilder(middleEntry);
  middleBuilder.CreateRetVoid();

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dynamic_sp_guard_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *calleePtr8 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                              "stack8.address"),
      ptrType);
  calleeBuilder.CreateStore(
      calleeBuilder.CreateLoad(i64Type, calleePtr8, "stack8.load"), sinkA);
  llvm::Value *calleePtr16 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 16),
                              "stack16.address"),
      ptrType);
  calleeBuilder.CreateStore(
      calleeBuilder.CreateLoad(i64Type, calleePtr16, "stack16.load"), sinkB);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "dynamic_sp_guard_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::AllocaInst *frame = callerBuilder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  callerBuilder.CreateCall(keep, {frame});
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 999),
      callerBuilder.CreateInBoundsGEP(
          i8Type, frame, llvm::ConstantInt::get(i64Type, 0)));
  llvm::Value *callerRsp =
      loadRegister(callerBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *dyn = callerBuilder.CreateLoad(i64Type, dynAmount, "dyn.amount");
  llvm::Value *dynamicRsp = callerBuilder.CreateSub(
      callerRsp, dyn, "RSP.dynamic");
  storeRegister(callerBuilder, rsp, dynamicRsp, "RSP");
  llvm::Value *currentRsp =
      loadRegister(callerBuilder, rsp, "RSP", "RSP.current");
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0xaaa),
      callerBuilder.CreateIntToPtr(currentRsp, ptrType));
  callerBuilder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0xbbb),
      callerBuilder.CreateIntToPtr(
          callerBuilder.CreateAdd(currentRsp,
                                  llvm::ConstantInt::get(i64Type, 8),
                                  "push.slot1.address"),
          ptrType));
  callerBuilder.CreateCall(middle);
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "dynamic SP guard test left boundary nodes");
  callee = module.getFunction("dynamic_sp_guard_callee");
  caller = module.getFunction("dynamic_sp_guard_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "dynamic SP guard functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 0,
                 "stack params were not trimmed across the intervening call");
  }
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "dynamic_sp_guard_callee");
    ok &= expect(call != nullptr, "guarded dynamic SP call is missing");
    bool stole = false;
    if (call != nullptr) {
      for (unsigned index = 0; index < call->arg_size(); ++index) {
        if (const auto *constant =
                llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(index));
            constant != nullptr) {
          uint64_t value = constant->getZExtValue();
          stole |= value == 999 || value == 0xaaa || value == 0xbbb;
        }
      }
    }
    ok &= expect(!stole,
                 "dynamic SP call stole a value across the intervening call");
  }
  ok &= expect(!moduleHasCallsiteSpRemnant(module),
               "dynamic SP guard test kept a callsite_sp remnant");
  return ok && verifyOk(module,
                         "module failed verifier after dynamic SP guard test");
}

// 构造一个读取 [RSP.entry + 8] 的 i64 栈形参 callee，结果存到 sink。
llvm::Function *createTailCallStackCallee(llvm::Module &module,
                                          llvm::GlobalVariable *rsp,
                                          llvm::GlobalVariable *sink,
                                          const char *name) {
  llvm::LLVMContext &context = module.getContext();
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", callee));
  llvm::Value *calleeRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *pointer = builder.CreateIntToPtr(
      builder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                        "stack8.address"),
      ptrType);
  llvm::Value *incoming = builder.CreateLoad(i64Type, pointer, "stack8.load");
  builder.CreateStore(incoming, sink);
  builder.CreateRetVoid();
  return callee;
}

// 正例（复刻 FUN_8da170）：caller 读入口栈形参 i32 [RSP.entry+8]，算出 i64
// 后原地 store i64 回 [RSP.entry+8]，再经 callsite_sp(%RSP.entry) 尾调用
// callee（callee 需要 i64 stack+8）。修复后：tail call 实参必须是计算后的
// 新值（不是静默 0），caller 的 load i32 替换为形参，死 store i64 被清理。
bool testTailCallInPlaceStackOverwritePassesNewValue() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-stack-overwrite", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *cf = createRegisterGlobal(module, "CF", i8Type, 0, 1);
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tailcall_stack_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = createTailCallStackCallee(
      module, rsp, sink, "tailcall_stack_callee");
  // 让 callee 的摘要声明它可能改写标志位寄存器，确保 caller 的 flag 写入
  // 在尾调用边界生成 call_out.i8（复刻 FUN_8da170 的边界形态）。
  {
    llvm::IRBuilder<> flagClobber(callee->getEntryBlock().getTerminator());
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), cf);
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), sf);
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), pf);
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tailcall_stack_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    // 触发 Phase 1 动态 SP 标记：静态 frame 无效且曾有 @RSP 写。
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "incoming.slot.address"),
        ptrType);
    llvm::Value *oldValue =
        builder.CreateLoad(i32Type, slotPointer, "stack8.old");
    llvm::Value *newValue =
        builder.CreateZExt(oldValue, i64Type, "stack8.new");
    builder.CreateStore(newValue, slotPointer);
    // 复刻 FUN_8da170 完整尾声标志位计算：%RSP.entry 的裸 offset 0 值
    // 只流入严格丢弃高位地址信息的标志位链：
    //   icmp ult -> CF；
    //   lshr 63 -> trunc i8 -> SF；
    //   trunc i8 -> ctpop.i8 -> and 1 -> xor 1 -> PF。
    // flag 写入发生在尾调用之前，因此 local SSA 会在尾调用边界把它们物化成
    // call_out.i8；这些裸 entry 值不应被视为地址逃逸而阻止死 store 清理。
    llvm::Value *epilogueCmp = builder.CreateICmpULT(
        callerRsp, llvm::ConstantInt::get(i64Type, 24), "epilogue.cf.cmp");
    llvm::Value *epilogueCf =
        builder.CreateZExt(epilogueCmp, i8Type, "epilogue.cf");
    storeRegister(builder, cf, epilogueCf, "CF", 1);
    llvm::Value *epilogueShift = builder.CreateLShr(
        callerRsp, llvm::ConstantInt::get(i64Type, 63), "epilogue.sf.lshr");
    llvm::Value *epilogueSf =
        builder.CreateTrunc(epilogueShift, i8Type, "epilogue.sf");
    storeRegister(builder, sf, epilogueSf, "SF", 1);
    llvm::Value *epilogueTrunc =
        builder.CreateTrunc(callerRsp, i8Type, "epilogue.pf.trunc");
    llvm::Function *ctpop = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::ctpop, {i8Type});
    llvm::Value *epiloguePop =
        builder.CreateCall(ctpop, {epilogueTrunc}, "epilogue.pf.pop");
    llvm::Value *epilogueAnd = builder.CreateAnd(
        epiloguePop, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf.and");
    llvm::Value *epiloguePf = builder.CreateXor(
        epilogueAnd, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf");
    storeRegister(builder, pf, epiloguePf, "PF", 1);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  bool ok = true;
  llvm::CallInst *cfCallOut = nullptr;
  llvm::CallInst *sfCallOut = nullptr;
  llvm::CallInst *pfCallOut = nullptr;
  if (llvm::Function *localCaller =
          module.getFunction("tailcall_stack_caller")) {
    for (llvm::Instruction &inst : llvm::instructions(*localCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (!info ||
          info->Kind != notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut ||
          info->BitWidth != 8) {
        continue;
      }
      if (info->Global == cf) {
        cfCallOut = call;
      } else if (info->Global == sf) {
        sfCallOut = call;
      } else if (info->Global == pf) {
        pfCallOut = call;
      }
    }
  }
  ok &= expect(cfCallOut != nullptr && sfCallOut != nullptr &&
                   pfCallOut != nullptr,
               "tail call flag store did not produce call_out.i8 boundaries");
  if (pfCallOut != nullptr) {
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> pfInfo =
        notdec::bin2llvm::parseNativeRegisterBoundary(*pfCallOut);
    const auto *pfBinary = pfInfo == std::nullopt
                               ? nullptr
                               : llvm::dyn_cast<llvm::BinaryOperator>(
                                     pfInfo->Value);
    ok &= expect(pfBinary != nullptr &&
                     pfBinary->getOpcode() == llvm::Instruction::Xor,
                 "PF call_out.i8 was not fed by the ctpop/and/xor chain");
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "tail call stack overwrite test left boundary nodes");
  callee = module.getFunction("tailcall_stack_callee");
  caller = module.getFunction("tailcall_stack_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "tail call stack overwrite functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(64) &&
                     callee->getArg(0)->getName() == "stack+8.arg",
                 "tail call callee did not recover i64 stack+8 param");
  }
  if (caller != nullptr) {
    ok &= expect(caller->arg_size() == 1 &&
                     caller->getArg(0)->getType()->isIntegerTy(32) &&
                     caller->getArg(0)->getName() == "stack+8.arg",
                 "tail call caller did not recover i32 stack+8 param");
    const llvm::CallBase *call = findCallTo(*caller, "tailcall_stack_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "tail call was not rewritten with one stack arg");
    if (call != nullptr && call->arg_size() == 1) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "rewritten tail call lost its tail-call marker");
      const llvm::Value *arg = call->getArgOperand(0);
      const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(arg);
      ok &= expect(constant == nullptr || constant->getZExtValue() != 0,
                   "tail call stack argument was silently zeroed");
      bool derivedFromEntryParam = false;
      if (caller->arg_size() >= 1) {
        llvm::SmallVector<const llvm::Value *, 8> worklist{arg};
        llvm::SmallPtrSet<const llvm::Value *, 16> seen;
        while (!worklist.empty()) {
          const llvm::Value *current = worklist.pop_back_val();
          if (current == nullptr || !seen.insert(current).second) {
            continue;
          }
          if (current == caller->getArg(0)) {
            derivedFromEntryParam = true;
            break;
          }
          const auto *inst = llvm::dyn_cast<llvm::Instruction>(current);
          if (inst == nullptr || llvm::isa<llvm::CallBase>(inst)) {
            continue;
          }
          for (const llvm::Use &operand : inst->operands()) {
            worklist.push_back(operand.get());
          }
        }
      }
      ok &= expect(derivedFromEntryParam,
                   "tail call stack argument is not derived from the computed "
                   "new value");
    }
    // 死 store i64 必须已清理：caller 中不应再有写非全局栈内存的 store。
    const llvm::StoreInst *retainedStackStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      if (llvm::isa<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts())) {
        continue;
      }
      retainedStackStore = store;
      break;
    }
    ok &= expect(retainedStackStore == nullptr,
                 "dead tail-call stack overwrite store was not cleaned up");
    // 原 load i32 已被入口形参替换，caller 不应再有 i32 load。
    bool keptI32Load = false;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load != nullptr && load->getType()->isIntegerTy(32)) {
        keptI32Load = true;
        break;
      }
    }
    ok &= expect(!keptI32Load,
                 "caller kept the original i32 stack load instead of using the "
                 "stack param");
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "tail call stack overwrite test kept a %RSP load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after tail call stack overwrite test");
}

// 负例 1（非 tail call 普通 call）：callee 的 stack+8 对应调用点 SP+0
// （StackOffset - StackShift = 8 - 8 = 0），普通调用仍必须减 StackShift。
bool testNonTailCallStackArgStillSubtractsStackShift() {
  llvm::LLVMContext context;
  llvm::Module module("interface-non-tail-call-stack-shift", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "nontail_stack_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const uint64_t wanted = 0x1122334455667788ULL;

  llvm::Function *callee = createTailCallStackCallee(
      module, rsp, sink, "nontail_stack_callee");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "nontail_stack_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer =
        builder.CreateIntToPtr(callerRsp, ptrType, "outgoing.slot.ptr");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, wanted), slotPointer);
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "non-tail stack shift test left boundary nodes");
  callee = module.getFunction("nontail_stack_callee");
  caller = module.getFunction("nontail_stack_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "non-tail stack shift functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getName() == "stack+8.arg",
                 "non-tail callee did not recover stack+8 param");
  }
  if (caller != nullptr) {
    const llvm::CallBase *call = findCallTo(*caller, "nontail_stack_callee");
    const auto *argument =
        call == nullptr || call->arg_size() != 1
            ? nullptr
            : llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    ok &= expect(argument != nullptr && argument->getZExtValue() == wanted,
                 "non-tail call did not subtract StackShift (SP+0 -> stack+8)");
  }
  ok &= expect(!moduleHasCallsiteSpRemnant(module),
               "non-tail stack shift test kept a callsite_sp remnant");
  return ok && verifyOk(module,
                        "module failed verifier after non-tail stack shift test");
}

// 负例 2：tail call 前 store 之后、call 之前还有 load 读回该槽。tail call
// 实参仍必须拿到新值，但 store 不得被提前误删（因为中间 load 依赖它）。
bool testTailCallStackStoreKeptWhenReloadedBeforeCall() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-stack-reload", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tailcall_reload_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = createTailCallStackCallee(
      module, rsp, sink, "tailcall_reload_callee");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tailcall_reload_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "incoming.slot.address"),
        ptrType);
    llvm::Value *oldValue =
        builder.CreateLoad(i32Type, slotPointer, "stack8.old");
    llvm::Value *newValue =
        builder.CreateZExt(oldValue, i64Type, "stack8.new");
    builder.CreateStore(newValue, slotPointer);
    // store 之后、call 之前的读回。volatile 阻止标准化简把该 load 当死指令
    // 删除，从而保留 store -> load 的真实依赖。
    llvm::LoadInst *readback =
        builder.CreateLoad(i32Type, slotPointer, "stack8.readback");
    readback->setVolatile(true);
    (void)readback;
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "tail call stack reload test left boundary nodes");
  callee = module.getFunction("tailcall_reload_callee");
  caller = module.getFunction("tailcall_reload_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "tail call stack reload functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getName() == "stack+8.arg",
                 "tail call reload callee did not recover stack+8 param");
  }
  if (caller != nullptr) {
    const llvm::StoreInst *retainedStackStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || store->getValueOperand()->getType() != i64Type) {
        continue;
      }
      if (llvm::isa<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts())) {
        continue;
      }
      retainedStackStore = store;
      break;
    }
    ok &= expect(retainedStackStore != nullptr,
                 "tail call stack store was wrongly deleted despite an "
                 "intervening reload");
    const llvm::CallBase *call = findCallTo(*caller, "tailcall_reload_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "tail call reload was not rewritten with one stack arg");
    if (call != nullptr && call->arg_size() == 1 && retainedStackStore != nullptr) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "tail call reload lost its tail-call marker");
      const auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      ok &= expect(constant == nullptr || constant->getZExtValue() != 0,
                   "tail call reload stack argument was silently zeroed");
      ok &= expect(call->getArgOperand(0) == retainedStackStore->getValueOperand(),
                   "tail call reload did not pass the computed new value");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after tail call stack reload test");
}

// 负例 3（store 前逃逸）：store 之前把 &[RSP.entry+8] 传给外部调用。
// 即便 tail call 栈实参仍正确传新值，已逃逸的入口栈槽 store 也不得删除。
bool testTailCallStackStoreKeptWhenAddressEscapesBeforeStore() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-stack-escape-before-store", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "escape_stack_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *escapeType = voidType;
  llvm::Function *escape = llvm::Function::Create(
      escapeType, llvm::GlobalValue::ExternalLinkage, "escape", module);

  llvm::Function *callee = createTailCallStackCallee(
      module, rsp, sink, "escape_stack_callee");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "escape_stack_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "incoming.slot.address"),
        ptrType);
    llvm::Value *oldValue =
        builder.CreateLoad(i32Type, slotPointer, "stack8.old");
    llvm::Value *newValue =
        builder.CreateZExt(oldValue, i64Type, "stack8.new");
    // store 之前逃逸：把 &[RSP.entry+8] 传给外部调用。按 lifted IR 的
    // ABI 形式先写入 RDI 再 call @escape；接口重建后该调用变为
    // call void @escape(i64 %escaped.addr)，地址使用存活到尾调用清理阶段。
    llvm::Value *escapedAddress = builder.CreateAdd(
        callerRsp, llvm::ConstantInt::get(i64Type, 8), "escaped.addr");
    storeRegister(builder, rdi, escapedAddress, "RDI");
    builder.CreateCall(escape);
    builder.CreateStore(newValue, slotPointer);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "escape before store test left boundary nodes");
  callee = module.getFunction("escape_stack_callee");
  caller = module.getFunction("escape_stack_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "escape before store functions are missing");
  if (caller != nullptr) {
    const llvm::CallBase *call = findCallTo(*caller, "escape_stack_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     call->getArgOperand(0)->getType()->isIntegerTy(64),
                 "escape before store tail call lost its new-value argument");
    if (call != nullptr && call->arg_size() == 1) {
      const auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      ok &= expect(constant == nullptr || constant->getZExtValue() != 0,
                   "escape before store tail call arg was silently zeroed");
    }
    const llvm::CallBase *escapeCall = findCallTo(*caller, "escape");
    ok &= expect(escapeCall != nullptr && escapeCall->arg_size() == 1 &&
                     escapeCall->getArgOperand(0)->getType()->isIntegerTy(64),
                 "escape call did not receive the escaped stack address");
    const llvm::StoreInst *retainedStackStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || store->getValueOperand()->getType() != i64Type) {
        continue;
      }
      if (llvm::isa<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts())) {
        continue;
      }
      retainedStackStore = store;
      break;
    }
    ok &= expect(retainedStackStore != nullptr,
                 "tail call stack store was wrongly deleted despite address "
                 "escaping before the store");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after escape-before-store test");
}

// 负例 4（宽 store 只覆盖部分字节）：caller 写 i64 到 [RSP.entry+8]，
// callee 只读 i32 同一地址。tail call 实参应传截断后的新值，但 8B store
// 只被消费了低 4 字节，不得删除整条 store。
bool testTailCallStackStoreKeptWhenOnlyPartiallyConsumed() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-stack-partial-consume", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_consume_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "partial_consume_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *calleeRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *pointer = builder.CreateIntToPtr(
        builder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.address"),
        ptrType);
    llvm::Value *incoming =
        builder.CreateLoad(i32Type, pointer, "stack8.load");
    builder.CreateStore(incoming, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "partial_consume_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryR9 = loadRegister(builder, r9, "R9", "R9.entry");
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "outgoing.slot.address"),
        ptrType);
    builder.CreateStore(entryR9, slotPointer);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "partial consume test left boundary nodes");
  callee = module.getFunction("partial_consume_callee");
  caller = module.getFunction("partial_consume_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "partial consume functions are missing");
  if (caller != nullptr) {
    const llvm::StoreInst *retainedStackStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || store->getValueOperand()->getType() != i64Type) {
        continue;
      }
      if (llvm::isa<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts())) {
        continue;
      }
      retainedStackStore = store;
      break;
    }
    ok &= expect(retainedStackStore != nullptr,
                 "8-byte stack store was wrongly deleted when only 4 bytes "
                 "were consumed");
    const llvm::CallBase *call =
        findCallTo(*caller, "partial_consume_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     call->getArgOperand(0)->getType()->isIntegerTy(32),
                 "partial consume tail call did not pass a truncated i32 arg");
    if (call != nullptr && call->arg_size() == 1) {
      const auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      ok &= expect(constant == nullptr || constant->getZExtValue() != 0,
                   "partial consume tail call arg was silently zeroed");
    }
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after partial-consume test");
}

// 负例 5：store 与 tail call 之间有 fence seq_cst 原子内存序指令，
// 保守不得删除 store（即使 tail call 实参仍正确传新值）。
bool testTailCallStackStoreKeptAcrossFence() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-stack-fence", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fence_stack_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = createTailCallStackCallee(
      module, rsp, sink, "fence_stack_callee");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "fence_stack_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "incoming.slot.address"),
        ptrType);
    llvm::Value *oldValue =
        builder.CreateLoad(i32Type, slotPointer, "stack8.old");
    llvm::Value *newValue =
        builder.CreateZExt(oldValue, i64Type, "stack8.new");
    builder.CreateStore(newValue, slotPointer);
    builder.CreateFence(llvm::AtomicOrdering::SequentiallyConsistent);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "fence test left boundary nodes");
  callee = module.getFunction("fence_stack_callee");
  caller = module.getFunction("fence_stack_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "fence test functions are missing");
  if (caller != nullptr) {
    const llvm::StoreInst *retainedStackStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || store->getValueOperand()->getType() != i64Type) {
        continue;
      }
      if (llvm::isa<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts())) {
        continue;
      }
      retainedStackStore = store;
      break;
    }
    ok &= expect(retainedStackStore != nullptr,
                 "tail call stack store was wrongly deleted despite an "
                 "intervening fence");
    const llvm::CallBase *call = findCallTo(*caller, "fence_stack_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1 &&
                     call->getArgOperand(0)->getType()->isIntegerTy(64),
                 "fence case tail call did not pass the new-value argument");
  }
  bool sawFence = false;
  if (caller != nullptr) {
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (llvm::isa<llvm::FenceInst>(&inst)) {
        sawFence = true;
        break;
      }
    }
  }
  ok &= expect(sawFence, "fence test lost its fence instruction");
  return ok && verifyOk(module, "module failed verifier after fence test");
}

// 负例 6（exit 值操作数逃逸）：%addr = add i64 %RSP.entry, 8 作为值操作数
// 喂给 notdec.reg.exit.i64(@RAX, 0, %addr)。入口栈地址经 exit 边界值操作数
// 逃逸，即使其余条件都满足，死 store 也必须保留。
bool testTailCallStackStoreKeptWhenAddressFeedsExitValue() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-stack-escape-exit-value", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "escape_exit_value_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = createTailCallStackCallee(
      module, rsp, sink, "escape_exit_value_callee");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "escape_exit_value_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "incoming.slot.address"),
        ptrType);
    llvm::Value *oldValue =
        builder.CreateLoad(i32Type, slotPointer, "stack8.old");
    llvm::Value *newValue =
        builder.CreateZExt(oldValue, i64Type, "stack8.new");
    builder.CreateStore(newValue, slotPointer);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    llvm::Value *escapedAddress = builder.CreateAdd(
        callerRsp, llvm::ConstantInt::get(i64Type, 8), "escape.addr");
    storeRegister(builder, rax, escapedAddress, "RAX");
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  bool ok = true;
  bool sawExitWithAddress = false;
  if (llvm::Function *localCaller =
          module.getFunction("escape_exit_value_caller")) {
    for (llvm::Instruction &inst : llvm::instructions(*localCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (info &&
          info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::Exit &&
          info->Global == rax && info->Value != nullptr) {
        const auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(info->Value);
        if (binary != nullptr &&
            binary->getOpcode() == llvm::Instruction::Add) {
          sawExitWithAddress = true;
        }
      }
    }
  }
  ok &= expect(sawExitWithAddress,
               "escape exit value test did not produce exit.i64(@RAX, %addr)");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "escape exit value test left boundary nodes");
  caller = module.getFunction("escape_exit_value_caller");
  ok &= expect(caller != nullptr, "escape exit value caller is missing");
  if (caller != nullptr) {
    const llvm::StoreInst *retainedStackStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || store->getValueOperand()->getType() != i64Type) {
        continue;
      }
      if (llvm::isa<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts())) {
        continue;
      }
      retainedStackStore = store;
      break;
    }
    ok &= expect(retainedStackStore != nullptr,
                 "tail call stack store was wrongly deleted despite the "
                 "address escaping as exit.i64 value operand");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after escape-exit-value test");
}

// 负例 7（无损恒等变换后门）：%x = and i64 %RSP.entry, -1 把入口栈地址
// 恒等变换后 store 到 @RAX。And 不再是允许的尾声标志位首运算，必须判定
// 逃逸并保留死 store。
bool testTailCallStackStoreKeptWhenAndIdentityFlowsToRax() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-stack-escape-and-identity", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "escape_and_identity_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = createTailCallStackCallee(
      module, rsp, sink, "escape_and_identity_callee");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "escape_and_identity_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::Value *slotPointer = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "incoming.slot.address"),
        ptrType);
    llvm::Value *oldValue =
        builder.CreateLoad(i32Type, slotPointer, "stack8.old");
    llvm::Value *newValue =
        builder.CreateZExt(oldValue, i64Type, "stack8.new");
    builder.CreateStore(newValue, slotPointer);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    llvm::Value *identityMasked = llvm::BinaryOperator::CreateAnd(
        callerRsp, llvm::ConstantInt::get(i64Type, -1), "escape.and");
    builder.Insert(identityMasked);
    storeRegister(builder, rax, identityMasked, "RAX");
    builder.CreateRetVoid();
  }

  // 保留 `and i64 %RSP.entry, -1` 恒等变换形态，避免 InstCombine 把它折回
  // %RSP.entry：本用例专门验证 And 不再被当尾声标志位首运算放行。
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  bool ok = true;
  bool sawIdentityAnd = false;
  if (llvm::Function *localCaller =
          module.getFunction("escape_and_identity_caller")) {
    for (llvm::Instruction &inst : llvm::instructions(*localCaller)) {
      auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
      if (binary == nullptr ||
          binary->getOpcode() != llvm::Instruction::And ||
          binary->getType() != i64Type) {
        continue;
      }
      const auto *mask = llvm::dyn_cast<llvm::ConstantInt>(
          binary->getOperand(1));
      if (mask != nullptr && mask->isAllOnesValue()) {
        sawIdentityAnd = true;
      }
    }
  }
  ok &= expect(sawIdentityAnd,
               "escape and-identity test lost its and i64 -1 instruction");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "escape and-identity test left boundary nodes");
  caller = module.getFunction("escape_and_identity_caller");
  ok &= expect(caller != nullptr, "escape and-identity caller is missing");
  if (caller != nullptr) {
    const llvm::StoreInst *retainedStackStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr || store->getValueOperand()->getType() != i64Type) {
        continue;
      }
      if (llvm::isa<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts())) {
        continue;
      }
      retainedStackStore = store;
      break;
    }
    ok &= expect(retainedStackStore != nullptr,
                 "tail call stack store was wrongly deleted despite the "
                 "and i64 %RSP.entry, -1 identity transform");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after escape-and-identity test");
}

struct TailCallCommonRetFixture {
  llvm::Function *Caller = nullptr;
  llvm::WeakTrackingVH Store8;
  llvm::WeakTrackingVH Store16;
  llvm::WeakTrackingVH GuardLoad;
};

enum class TailCallCommonRetExtraLoad {
  None,
  LocalFrameFixed,
  LocalFrameCrossAddressSpace,
  LocalFrameCrossAddressSpaceRoundTrip,
  LocalFrameCrossAddressSpacePtrIntRoundTrip,
  LocalFrameCrossAddressSpaceBitReassembly,
  LocalFrameOutOfBounds,
  UnknownGlobal,
  VolatileLocalFrame,
};

TailCallCommonRetFixture createTailCallCommonRetCaller(
    llvm::Module &module, bool extraLoadInCommonRet, bool setCanaryMetadata,
    TailCallCommonRetExtraLoad extraLoad = TailCallCommonRetExtraLoad::None) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tailcall_common_ret_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "tailcall_common_ret_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *calleeRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *ptr8 = builder.CreateIntToPtr(
        builder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                          "callee.stack8.address"),
        ptrType);
    llvm::Value *value8 =
        builder.CreateLoad(i64Type, ptr8, "callee.stack8.load");
    llvm::Value *ptr16 = builder.CreateIntToPtr(
        builder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 16),
                          "callee.stack16.address"),
        ptrType);
    llvm::Value *value16 =
        builder.CreateLoad(i64Type, ptr16, "callee.stack16.load");
    llvm::Value *sum =
        builder.CreateAdd(value8, value16, "callee.stack.sum");
    builder.CreateStore(sum, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "tailcall_common_ret_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *commonRet =
      llvm::BasicBlock::Create(context, "common.ret", caller);
  llvm::StoreInst *store8 = nullptr;
  llvm::StoreInst *store16 = nullptr;
  llvm::Value *guardLoad = nullptr;
  llvm::AllocaInst *localFrame = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    // 触发 Phase 1 动态 SP 标记，让尾调用栈实参走 callsite_sp 路径。
    storeRegister(builder, rsp, callerRsp, "RSP");
    if (extraLoad == TailCallCommonRetExtraLoad::LocalFrameFixed) {
      llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
      localFrame = builder.CreateAlloca(
          llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
      llvm::FunctionCallee clobber = module.getOrInsertFunction(
          "tailcall_common_ret_local_frame_clobber",
          llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                                  false));
      builder.CreateCall(clobber, {localFrame});
    }
    llvm::Value *ptr8 = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "outgoing.stack8.address"),
        ptrType, "outgoing.stack8.ptr");
    store8 = builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0x1111222233334444ULL), ptr8);
    llvm::Value *ptr16 = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 16),
                          "outgoing.stack16.address"),
        ptrType, "outgoing.stack16.ptr");
    store16 = builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0x5555666677778888ULL), ptr16);
    if (extraLoad == TailCallCommonRetExtraLoad::LocalFrameFixed ||
        extraLoad == TailCallCommonRetExtraLoad::VolatileLocalFrame ||
        extraLoad == TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpace ||
        extraLoad ==
            TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpaceRoundTrip ||
        extraLoad ==
            TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpaceBitReassembly ||
        extraLoad ==
            TailCallCommonRetExtraLoad::
                LocalFrameCrossAddressSpacePtrIntRoundTrip ||
        extraLoad == TailCallCommonRetExtraLoad::LocalFrameOutOfBounds) {
      llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
      llvm::AllocaInst *frame = localFrame;
      if (frame == nullptr) {
        frame = builder.CreateAlloca(
            llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
      }
      int64_t slotOffset =
          extraLoad == TailCallCommonRetExtraLoad::LocalFrameOutOfBounds ? 60
                                                                         : 32;
      llvm::Value *calleeSavedSlot = builder.CreateConstGEP1_64(
          i8Type, frame, slotOffset, "callee.saved.slot");
      llvm::Value *calleeSavedPointer = calleeSavedSlot;
      if (extraLoad ==
          TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpace) {
        calleeSavedPointer = builder.CreateAddrSpaceCast(
            calleeSavedSlot, llvm::PointerType::get(context, 1),
            "callee.saved.as1.slot");
      } else if (extraLoad ==
                 TailCallCommonRetExtraLoad::
                     LocalFrameCrossAddressSpaceRoundTrip) {
        llvm::Value *as1Pointer = builder.CreateAddrSpaceCast(
            calleeSavedSlot, llvm::PointerType::get(context, 1),
            "callee.saved.as1.slot");
        calleeSavedPointer = builder.CreateAddrSpaceCast(
            as1Pointer, ptrType, "callee.saved.as0.slot");
      } else if (extraLoad ==
                 TailCallCommonRetExtraLoad::
                     LocalFrameCrossAddressSpacePtrIntRoundTrip) {
        llvm::Value *as0Integer = builder.CreatePtrToInt(
            calleeSavedSlot, i64Type, "callee.saved.as0.int");
        llvm::Value *as1Pointer = builder.CreateIntToPtr(
            as0Integer, llvm::PointerType::get(context, 1),
            "callee.saved.as1.slot");
        llvm::Value *as1Integer = builder.CreatePtrToInt(
            as1Pointer, i64Type, "callee.saved.as1.int");
        calleeSavedPointer = builder.CreateIntToPtr(
            as1Integer, ptrType, "callee.saved.as0.slot");
      } else if (extraLoad ==
                 TailCallCommonRetExtraLoad::
                     LocalFrameCrossAddressSpaceBitReassembly) {
        llvm::Value *as1Pointer = builder.CreateAddrSpaceCast(
            calleeSavedSlot, llvm::PointerType::get(context, 1),
            "callee.saved.as1.slot");
        llvm::Value *as1Integer = builder.CreatePtrToInt(
            as1Pointer, i64Type, "callee.saved.as1.int");
        llvm::Value *lowBits = builder.CreateAnd(
            as1Integer, llvm::ConstantInt::get(i64Type, 0xffffffffULL),
            "callee.saved.lo");
        llvm::Value *shifted = builder.CreateLShr(
            as1Integer, llvm::ConstantInt::get(i64Type, 32),
            "callee.saved.hi.shift");
        llvm::Value *highBits = builder.CreateShl(
            shifted, llvm::ConstantInt::get(i64Type, 32),
            "callee.saved.hi");
        llvm::Value *reassembled =
            builder.CreateOr(lowBits, highBits, "callee.saved.reassembled");
        calleeSavedPointer = builder.CreateIntToPtr(
            reassembled, ptrType, "callee.saved.as0.slot");
      }
      llvm::LoadInst *calleeSavedLoad = builder.CreateLoad(
          i64Type, calleeSavedPointer, "callee.saved.load");
      guardLoad = calleeSavedLoad;
      if (extraLoad == TailCallCommonRetExtraLoad::VolatileLocalFrame) {
        calleeSavedLoad->setVolatile(true);
      } else {
        std::string savedRegisterName = "RAX";
        llvm::GlobalVariable *savedRegister =
            module.getGlobalVariable(savedRegisterName);
        if (savedRegister == nullptr) {
          savedRegister =
              createRegisterGlobal(module, savedRegisterName);
        }
        storeRegister(builder, savedRegister, calleeSavedLoad,
                      savedRegisterName);
      }
    } else if (extraLoad == TailCallCommonRetExtraLoad::UnknownGlobal) {
      auto *unknownGlobal = new llvm::GlobalVariable(
          module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
          "tailcall_common_ret_caller_unknown_mem");
      llvm::LoadInst *unknownLoad =
          builder.CreateLoad(i64Type, unknownGlobal, "unknown.mem.load");
      guardLoad = unknownLoad;
      llvm::GlobalVariable *rax = module.getGlobalVariable("RAX");
      if (rax == nullptr) {
        rax = createRegisterGlobal(module, "RAX");
      }
      storeRegister(builder, rax, unknownLoad, "RAX");
    }
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateBr(commonRet);
  }
  {
    llvm::IRBuilder<> builder(commonRet);
    llvm::PHINode *phi =
        builder.CreatePHI(i64Type, 1, "common.ret.phi");
    phi->addIncoming(llvm::ConstantInt::get(i64Type, 0), entry);
    if (extraLoadInCommonRet) {
      auto *extraGlobal = new llvm::GlobalVariable(
          module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
          "tailcall_common_ret_extra_mem");
      llvm::LoadInst *extraLoad =
          builder.CreateLoad(i64Type, extraGlobal, "common.ret.extra.load");
      extraLoad->setVolatile(true);
    }
    builder.CreateRetVoid();
  }
  if (setCanaryMetadata) {
    caller->setMetadata("notdec.canary.check_removed",
                        llvm::MDNode::get(context, {}));
  }

  TailCallCommonRetFixture fixture;
  fixture.Caller = caller;
  fixture.Store8 = llvm::WeakTrackingVH(store8);
  fixture.Store16 = llvm::WeakTrackingVH(store16);
  if (guardLoad != nullptr) {
    fixture.GuardLoad = llvm::WeakTrackingVH(guardLoad);
  }
  return fixture;
}

// 正例：尾调用前写 [RSP.entry+8]/[RSP.entry+16]，尾调用后经无条件分支到
// 仅含 phi + ret 的 common.ret。死 store 必须沿无条件分支链完成安全扫描后
// 清理，最终无残留 @RSP 读，且 !notdec.canary.check_removed 临时函数级
// metadata 不得泄漏到最终 IR。
bool testTailCallStackStoresErasedAcrossCommonRetBranch() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-common-ret", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  TailCallCommonRetFixture fixture =
      createTailCallCommonRetCaller(module, /*extraLoadInCommonRet=*/false,
                                    /*setCanaryMetadata=*/true);
  llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
  bool ok = expect(fixture.Caller != nullptr &&
                       fixture.Caller->getMetadata(
                           "notdec.canary.check_removed") != nullptr,
                   "common.ret caller did not start with canary metadata");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "common.ret tail-call case left boundary nodes");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) ==
                   nullptr,
               "common.ret tail-call kept the [RSP.entry+8] dead store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store16) ==
                   nullptr,
               "common.ret tail-call kept the [RSP.entry+16] dead store");
  llvm::Function *caller = module.getFunction("tailcall_common_ret_caller");
  ok &= expect(caller != nullptr, "common.ret caller is missing");
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "tailcall_common_ret_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "common.ret tail call lost its two stack arguments");
    if (call != nullptr) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "common.ret tail call lost its tail marker");
    }
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "common.ret tail call kept a residual %RSP load");
  bool metadataLeaked = false;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    if (function.getMetadata("notdec.canary.check_removed") != nullptr) {
      metadataLeaked = true;
    }
  }
  ok &= expect(!metadataLeaked,
               "temporary notdec.canary.check_removed metadata leaked into "
               "final IR");
  return ok && verifyOk(module,
                        "module failed verifier after common.ret tail-call "
                        "cleanup test");
}

// 负例：common.ret 在 ret 前含非寄存器内存 load 时，跨分支链的扫描必须
// 保守保留 [RSP.entry+off] store，不能误判为死写出。
bool testTailCallStackStoresKeptWhenCommonRetLoadsMemory() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-common-ret-load", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  TailCallCommonRetFixture fixture =
      createTailCallCommonRetCaller(module, /*extraLoadInCommonRet=*/true,
                                    /*setCanaryMetadata=*/false);

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "common.ret load guard test left boundary nodes");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) !=
                   nullptr,
               "common.ret non-register load erased the [RSP.entry+8] store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store16) !=
                   nullptr,
               "common.ret non-register load erased the [RSP.entry+16] store");
  llvm::Function *caller = module.getFunction("tailcall_common_ret_caller");
  ok &= expect(caller != nullptr, "common.ret load guard caller is missing");
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "tailcall_common_ret_callee");
    ok &= expect(
        call != nullptr && call->arg_size() == 2,
        "common.ret load guard tail call lost its two stack arguments");
    if (call != nullptr) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "common.ret load guard tail call lost its tail marker");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after common.ret load guard "
                        "test");
}

// 正例：尾调用传出栈参 store 与 tail call 之间存在从 %notdec_stack.native
// 合法固定偏移 32 加载 callee-saved（随后写回 @R15）的 load。本地帧对象
// 位于 EntryStackPointer 之下，与 [RSP.entry+8/+16] 严格不相交，护栏必须
// 放行并清理死 store，最终 @RSP 读归零。
bool testTailCallStackStoresErasedWithLocalFrameReloadBeforeCall() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-local-frame-reload", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  TailCallCommonRetFixture fixture = createTailCallCommonRetCaller(
      module, /*extraLoadInCommonRet=*/false, /*setCanaryMetadata=*/false,
      TailCallCommonRetExtraLoad::LocalFrameFixed);
  llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  bool sawFrameLoad = false;
  for (const llvm::Instruction &inst : llvm::instructions(*fixture.Caller)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
        load != nullptr && load->getName() == "callee.saved.load") {
      sawFrameLoad = true;
    }
  }
  bool ok = expect(sawFrameLoad,
                   "local-frame reload test lost its callee-saved frame load");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "local-frame reload tail-call case left boundary nodes");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) ==
                   nullptr,
               "local-frame reload tail call kept the [RSP.entry+8] store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store16) ==
                   nullptr,
               "local-frame reload tail call kept the [RSP.entry+16] store");
  llvm::Function *caller = module.getFunction("tailcall_common_ret_caller");
  ok &= expect(caller != nullptr, "local-frame reload caller is missing");
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "tailcall_common_ret_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "local-frame reload tail call lost its two stack arguments");
    if (call != nullptr) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "local-frame reload tail call lost its tail marker");
    }
    bool sawFrameReloadAfterRewrite = false;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr) {
        continue;
      }
      const llvm::Value *pointer = load->getPointerOperand();
      if (load->getName() == "callee.saved.load" ||
          (pointer != nullptr &&
           pointer->getName() == "callee.saved.slot")) {
        sawFrameReloadAfterRewrite = true;
      }
    }
    ok &= expect(sawFrameReloadAfterRewrite,
                 "local-frame reload tail call removed the callee-saved "
                 "frame reload");
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "local-frame reload tail call kept a residual %RSP load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after local-frame reload tail-call "
                   "cleanup test");
}

// 负例：store 与 tail call 之间存在读取未知非帧全局地址的非 volatile
// load、读取本地帧固定偏移的 volatile load、跨地址空间 addrspacecast
// 本地帧 load（含往返 addrspacecast 回到 AS0）或越界偏移的本地帧 load。
// 它们都不能证明与调用者入口栈槽不相交/无观察，护栏必须保守保留
// [RSP.entry+8/+16] store。
bool testTailCallStackStoresKeptWithUnknownOrVolatileLoadBeforeCall() {
  auto runCase = [](TailCallCommonRetExtraLoad kind,
                    llvm::StringRef moduleName, const char *description) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    if (kind == TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpace ||
        kind ==
            TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpaceRoundTrip ||
        kind ==
            TailCallCommonRetExtraLoad::
                LocalFrameCrossAddressSpacePtrIntRoundTrip ||
        kind == TailCallCommonRetExtraLoad::
                    LocalFrameCrossAddressSpaceBitReassembly) {
      module.setDataLayout("e-p:64:64-p1:64:64");
    } else {
      module.setDataLayout("e-p:64:64");
    }
    attachX64StackTestAbi(module);
    TailCallCommonRetFixture fixture = createTailCallCommonRetCaller(
        module, /*extraLoadInCommonRet=*/false, /*setCanaryMetadata=*/false,
        kind);

    notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
    localSsaOptions.RunStandardSimplification = false;
    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
    bool ok = expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.GuardLoad) != nullptr,
        (std::string(description) +
         " lost its guardrail load after LocalRegisterSSA")
            .c_str());
    notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
        notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
    if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }

    auto expectWith = [](bool condition, const std::string &message) {
      return expect(condition, message.c_str());
    };
    ok &= expectWith(summary.RemainingBoundaryNodes == 0,
                     std::string(description) + " left boundary nodes");
    ok &= expectWith(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) != nullptr,
        std::string(description) + " erased the [RSP.entry+8] store");
    ok &= expectWith(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store16) != nullptr,
        std::string(description) + " erased the [RSP.entry+16] store");
    llvm::Function *caller = module.getFunction("tailcall_common_ret_caller");
    ok &= expectWith(caller != nullptr,
                     std::string(description) + " caller is missing");
    if (caller != nullptr) {
      const llvm::CallBase *call =
          findCallTo(*caller, "tailcall_common_ret_callee");
      ok &= expectWith(
          call != nullptr && call->arg_size() == 2,
          std::string(description) + " tail call lost its two stack arguments");
      if (call != nullptr) {
        const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
        ok &= expectWith(callInst != nullptr && callInst->isTailCall(),
                         std::string(description) +
                             " tail call lost its marker");
      }
    }
    return ok && verifyOk(module, (std::string(description) +
                                   " failed module verifier")
                                      .c_str());
  };
  bool ok = runCase(TailCallCommonRetExtraLoad::UnknownGlobal,
                    "interface-tail-call-unknown-load",
                    "unknown pointer load tail-call guard");
  ok &= runCase(TailCallCommonRetExtraLoad::VolatileLocalFrame,
                "interface-tail-call-volatile-frame-load",
                "volatile local-frame load tail-call guard");
  ok &= runCase(TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpace,
                "interface-tail-call-cross-as-frame-load",
                "cross-AS addrspacecast local-frame load tail-call guard");
  ok &= runCase(
      TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpaceRoundTrip,
      "interface-tail-call-cross-as-roundtrip-frame-load",
      "cross-AS addrspacecast roundtrip local-frame load tail-call guard");
  ok &= runCase(
      TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpacePtrIntRoundTrip,
      "interface-tail-call-cross-as-ptrint-roundtrip-frame-load",
      "cross-AS ptrtoint/inttoptr roundtrip local-frame load tail-call "
      "guard");
  ok &= runCase(
      TailCallCommonRetExtraLoad::LocalFrameCrossAddressSpaceBitReassembly,
      "interface-tail-call-cross-as-bit-reassembly-frame-load",
      "cross-AS addrspacecast And/Shl bit-reassembly local-frame load "
      "tail-call guard");
  ok &= runCase(TailCallCommonRetExtraLoad::LocalFrameOutOfBounds,
                "interface-tail-call-oob-frame-load",
                "out-of-bounds local-frame load tail-call guard");
  return ok;
}

// T2：caller 以单条 i80 写（10 字节）写 notdec_stack.native+0，传递
// SysV x86-64 long double 的 16 字节对齐栈槽；callee 按两个 i64 分别读
// [RSP.entry+8]（frame+0 低 64 位）与 [RSP.entry+16]（frame+8 高半段，
// 其中 [frame+10, frame+16) 是 ABI 填充尾、从未被写入）。第二个槽必须
// 按相对偏移 8 经 lshr 64 提取高 16 位再零扩展，绝不能把低 64 位 trunc
// 后冒充高半段，也不能因填充尾未写而丢掉该栈形参。
bool testStoreI80ExtractsHighSliceForPaddedStackSlot() {
  llvm::LLVMContext context;
  llvm::Module module("interface-store-i80-high-slice", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i80Type = llvm::IntegerType::get(context, 80);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RAX");
  auto *lowSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "store_i80_low_sink");
  auto *highSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "store_i80_high_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "store_i80_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeRsp =
      loadRegister(calleeBuilder, rsp, "RSP", "RSP.entry");
  llvm::Value *ptr8 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                              "stack8.address"),
      ptrType);
  calleeBuilder.CreateStore(
      calleeBuilder.CreateLoad(i64Type, ptr8, "stack8.load"), lowSink);
  llvm::Value *ptr16 = calleeBuilder.CreateIntToPtr(
      calleeBuilder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 16),
                              "stack16.address"),
      ptrType);
  calleeBuilder.CreateStore(
      calleeBuilder.CreateLoad(i64Type, ptr16, "stack16.load"), highSink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "store_i80_caller",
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
      callerRsp, llvm::ConstantInt::get(i64Type, 32), "RSP.adjust");
  storeRegister(callerBuilder, rsp, adjustedRsp, "RSP");
  // 高半段必须与低 64 位不同且不能被常量折叠藏掉：纯常量高位
  // （0x4001 << 64）会被 IRBuilder 在提取时直接折成常量 0x4001、
  // lshr 节点消失 assert 不到。故高位取 @RDI*@RSI 的 i80 乘积高位再
  // 或上 0x4001 << 64——乘积高位是数据依赖的，lshr 64 无法被折掉；
  // 若高半段被误截断成低 64 位，lshr 64 的断言就会失败。
  llvm::Value *rdiValue =
      loadRegister(callerBuilder, rdi, "RDI", "RDI.entry");
  llvm::Value *rsiValue =
      loadRegister(callerBuilder, rsi, "RSI", "RSI.entry");
  llvm::Value *product = callerBuilder.CreateMul(
      callerBuilder.CreateZExt(rdiValue, i80Type, "i80.value.rdi.ext"),
      callerBuilder.CreateZExt(rsiValue, i80Type, "i80.value.rsi.ext"),
      "i80.value.mul");
  llvm::Value *highBits = llvm::ConstantInt::get(
      i80Type, llvm::APInt(80, 0x4001ULL).shl(64));
  llvm::Value *value80 =
      callerBuilder.CreateOr(product, highBits, "i80.value");
  callerBuilder.CreateStore(value80, frame);
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "store i80 high-slice test left boundary nodes");
  callee = module.getFunction("store_i80_callee");
  caller = module.getFunction("store_i80_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "store i80 high-slice functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->arg_size() == 2,
                 "callee did not recover both i64 stack params");
    if (callee->arg_size() == 2) {
      ok &= expect(callee->getArg(0)->getType()->isIntegerTy(64) &&
                       callee->getArg(0)->getName() == "stack+8.arg",
                   "first recovered stack param is not i64 stack+8.arg");
      ok &= expect(callee->getArg(1)->getType()->isIntegerTy(64) &&
                       callee->getArg(1)->getName() == "stack+16.arg",
                   "second recovered stack param is not i64 stack+16.arg");
    }
  }
  if (caller != nullptr) {
    const llvm::CallBase *call = findCallTo(*caller, "store_i80_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "store i80 call did not get two stack args");
    if (call != nullptr && call->arg_size() == 2) {
      bool hasLshr64 = false;
      llvm::SmallVector<const llvm::Value *, 16> worklist{
          call->getArgOperand(1)};
      llvm::SmallPtrSet<const llvm::Value *, 16> seen;
      while (!worklist.empty()) {
        const llvm::Value *current = worklist.pop_back_val();
        if (current == nullptr || !seen.insert(current).second) {
          continue;
        }
        if (const auto *binary =
                llvm::dyn_cast<llvm::BinaryOperator>(current);
            binary != nullptr &&
            binary->getOpcode() == llvm::Instruction::LShr) {
          if (const auto *shift = llvm::dyn_cast<llvm::ConstantInt>(
                  binary->getOperand(1));
              shift != nullptr && shift->getZExtValue() == 64) {
            hasLshr64 = true;
          }
        }
        if (const auto *inst = llvm::dyn_cast<llvm::Instruction>(current)) {
          for (const llvm::Use &operand : inst->operands()) {
            worklist.push_back(operand.get());
          }
        }
      }
      ok &= expect(hasLshr64,
                   "second stack arg was not extracted with lshr 64 from "
                   "the i80 value (low bits must not be truncated as the "
                   "high slice)");
    }
  }
  ok &= expect(countLoadsOfGlobal(module, rsp) == 0,
               "store i80 high-slice test kept a %RSP.entry load");
  return ok && verifyOk(
                  module,
                  "module failed verifier after store i80 high-slice test");
}

// caller-saved 非 ABI 返回寄存器假返回槽的端到端形态（FUN_2e80 类）：
// callee 写 RAX；负例中一条路径调外部函数 clobber RSI、另一条路径保留
// RSI 入口值，caller 调用后同时消费 RAX 与 RSI。正例中 callee 真正本地
// 定义 RSI 到出口。
bool runNonAbiRsiInterfaceCase(llvm::StringRef moduleName,
                               bool locallyDefinedRsi) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *sinkRax = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "nonabi_rsi_sink_rax");
  auto *sinkRsi = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "nonabi_rsi_sink_rsi");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "nonabi_rsi_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *externalClobber = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "nonabi_rsi_external_clobber", module);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "nonabi_rsi_callee",
      module);
  if (!locallyDefinedRsi) {
    llvm::BasicBlock *entryBlock =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *earlyBlock =
        llvm::BasicBlock::Create(context, "early", callee);
    llvm::BasicBlock *clobberBlock =
        llvm::BasicBlock::Create(context, "clobber", callee);
    llvm::BasicBlock *mergeBlock =
        llvm::BasicBlock::Create(context, "merge", callee);
    llvm::IRBuilder<> entryBuilder(entryBlock);
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, clobberBlock, earlyBlock);
    llvm::IRBuilder<> earlyBuilder(earlyBlock);
    earlyBuilder.CreateBr(mergeBlock);
    llvm::IRBuilder<> clobberBuilder(clobberBlock);
    storeRegister(clobberBuilder, rsi, llvm::ConstantInt::get(i64, 0), "RSI");
    clobberBuilder.CreateCall(externalClobber);
    clobberBuilder.CreateBr(mergeBlock);
    llvm::IRBuilder<> mergeBuilder(mergeBlock);
    storeRegister(mergeBuilder, rax, llvm::ConstantInt::get(i64, 7), "RAX");
    mergeBuilder.CreateRetVoid();
  } else {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64, 42), "RSI");
    storeRegister(builder, rax, llvm::ConstantInt::get(i64, 7), "RAX");
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "nonabi_rsi_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(callee);
    llvm::Value *returnedRax = loadRegister(builder, rax, "RAX", "returned.rax");
    builder.CreateStore(returnedRax, sinkRax);
    llvm::Value *returnedRsi = loadRegister(builder, rsi, "RSI", "returned.rsi");
    builder.CreateStore(returnedRsi, sinkRsi);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("nonabi_rsi_callee");
  caller = module.getFunction("nonabi_rsi_caller");
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "non-ABI RSI interface functions are missing");
  if (!ok) {
    return false;
  }

  auto countRegisterReads = [](llvm::Function &function,
                               llvm::GlobalVariable *global) {
    unsigned count = 0;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getPointerOperand()->stripPointerCasts() == global) {
          ++count;
        }
        continue;
      }
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
                partial =
                    notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
          if (partial->Global == global) {
            ++count;
          }
        }
      }
    }
    return count;
  };

  const llvm::CallBase *calleeCall = findCallTo(*caller, "nonabi_rsi_callee");
  ok &= expect(calleeCall != nullptr,
               "caller does not call the non-ABI RSI callee");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived the non-ABI RSI interface rewrite");
  ok &= expect(!functionHasRegisterRead(*callee, rsi),
               "callee body still contains an @RSI register read");
  if (!locallyDefinedRsi) {
    // 负例：callee 只能有 RAX 单返回，不能被撑成 {RAX, RSI} 结构体；
    // caller 对已被 clobber 的 RSI 只保留 1 条诚实的边界寄存器读。
    ok &= expect(callee->getReturnType()->isIntegerTy(64),
                 "fake RSI return slot widened callee to a struct return");
    ok &= expect(countRegisterReads(*caller, rsi) == 1,
                 "caller does not have exactly one RSI clobber_read");
  } else {
    // 正例：callee 真正定义 RSI，返回槽必须包含 RSI，caller 通过调用
    // 返回值接收，不落 RSI 寄存器读。
    ok &= expect(callee->getReturnType()->isStructTy(),
                 "locally defined RSI was not kept as a return slot");
    if (auto *structType =
            llvm::dyn_cast<llvm::StructType>(callee->getReturnType())) {
      ok &= expect(structType->getNumElements() == 2,
                   "callee return does not have both RAX and RSI slots");
      for (unsigned index = 0; index < structType->getNumElements(); ++index) {
        ok &= expect(structType->getElementType(index)->isIntegerTy(64),
                     "callee return slot is not i64");
      }
    }
    ok &= expect(calleeCall != nullptr &&
                     calleeCall->getType()->isStructTy(),
                 "caller did not receive RSI through the call return value");
    ok &= expect(countRegisterReads(*caller, rsi) == 0,
                 "caller still reads @RSI although callee returns it");
  }
  return ok && verifyOk(module,
                        "module failed verifier after non-ABI RSI interface");
}

// 端到端负例：外部 clobber + 入口保留不得撑出 RSI 返回槽，caller 只留
// 1 条 RSI.clobber_read，callee 体内无 @RSI 读。
bool testNonAbiRsiFakeReturnSlotEndToEnd() {
  return runNonAbiRsiInterfaceCase("interface-nonabi-rsi-fake-return",
                                   /*locallyDefinedRsi=*/false);
}

// 端到端正例：callee 真正定义 RSI 到出口时仍作为返回槽，caller 通过
// 返回值接收而非 clobber_read。
bool testNonAbiRsiLocalDefinitionKeepsReturnSlotEndToEnd() {
  return runNonAbiRsiInterfaceCase("interface-nonabi-rsi-local-define",
                                   /*locallyDefinedRsi=*/true);
}

// 端到端回归：导出 wrapper（External 约定）调用内部 inner，inner 本地写
// RAX/R10；根调用者调用 wrapper 后读 RAX/R10。修复前 wrapper 的非 ABI R10
// call_out 观察会经 Phase 2 processCallOut 注入 wrapper LiveOut，再沿 wrapper
// 的 Exit(@R10) 反向注入 inner LiveOut，把 inner 撑成 {RAX, R10} 多字段返回
// 并留下无 caller 提取的死字段。修复后 inner 只能保留单 ABI 返回字段 RAX。
bool testExportedWrapperDoesNotLeakNonAbiFieldToInternalCallee() {
  llvm::LLVMContext context;
  llvm::Module module("interface-exported-wrapper-nonabi-return", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "exported_wrapper_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *inner = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "wrapper_inner_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", inner));
    storeRegister(builder, rax, llvm::ConstantInt::get(i64, 11), "RAX");
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 7), "R10");
    builder.CreateRetVoid();
  }
  llvm::Function *wrapper = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "exported_wrapper", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapper));
    builder.CreateCall(inner);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "wrapper_root_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(wrapper);
    llvm::Value *postRax = loadRegister(builder, rax, "RAX", "returned.rax");
    builder.CreateStore(postRax, sink);
    llvm::Value *postR10 = loadRegister(builder, r10, "R10", "returned.r10");
    builder.CreateStore(postR10, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  inner = module.getFunction("wrapper_inner_callee");
  wrapper = module.getFunction("exported_wrapper");
  caller = module.getFunction("wrapper_root_caller");
  bool ok = expect(inner != nullptr && wrapper != nullptr && caller != nullptr,
                   "exported wrapper interface functions are missing");
  if (!ok) {
    return false;
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "boundary nodes survived the exported wrapper rewrite");
  // inner 实际只写 ABI 主返回 RAX；非 ABI 的 R10 不能成为死返回字段。
  ok &= expect(!inner->getReturnType()->isStructTy(),
               "exported wrapper leaked a non-ABI field into inner return");
  ok &= expect(inner->getReturnType()->isIntegerTy(64),
               "inner did not keep its single ABI i64 return slot");
  ok &= expect(!wrapper->getReturnType()->isStructTy(),
               "exported wrapper grew a non-ABI struct return");
  ok &= expect(!functionHasRegisterRead(*inner, r10),
               "inner still contains an @R10 register read");
  const llvm::CallBase *innerCall = findCallTo(*wrapper, "wrapper_inner_callee");
  ok &= expect(innerCall != nullptr && !innerCall->getType()->isStructTy(),
               "caller did not receive a single-field inner return");
  for (llvm::Function *function : {inner, wrapper, caller}) {
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      ok &= expect(llvm::dyn_cast<llvm::ExtractValueInst>(&inst) == nullptr,
                   "caller must not extract a dead struct return field");
    }
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after exported wrapper interface");
}

// 传出栈实参窄写（xdectoumax 形状）：callee 以 i64 读 [RSP_entry+8] 的第
// 7 参栈槽，caller 把入口 R9 的低 32 位以 `store i32` 同起点写入该 8B 槽。
// mode 0 正例：caller 必须恢复 %R9.arg（i32），调用点实参必须是对它的
// zext（i32 -> i64），不得回退 i64 0。mode 1 负例：窄写之后同槽写入整宽
// 常量，实参必须用后写的常量、不误用旧窄写值。mode 2 负例：窄写偏移不
// 是槽起点（写高 4 字节），不得把该值冒充整槽实参。
bool runNarrowOutgoingStackArgCase(llvm::StringRef moduleName,
                                   llvm::StringRef callerName,
                                   llvm::StringRef calleeName, int mode) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName.str(), context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      moduleName.str() + "_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const uint64_t wanted = 0x1122334455667788ULL;
  const int64_t storeOffset = mode == 2 ? 4 : 0;

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, calleeName, module);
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
      voidType, llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::Value *entryR9 =
      loadRegister(callerBuilder, r9, "R9", "R9.entry");
  llvm::Value *entryPart =
      callerBuilder.CreateTrunc(entryR9, i32Type, "R9.entry_part");
  llvm::AllocaInst *frame = callerBuilder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  callerBuilder.CreateCall(keep, {frame});
  llvm::Value *slot = callerBuilder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, storeOffset),
      "outgoing.slot");
  callerBuilder.CreateStore(entryPart, slot);
  if (mode == 1) {
    llvm::Value *slot0 = callerBuilder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 0), "outgoing.cover");
    callerBuilder.CreateStore(
        llvm::ConstantInt::get(i64Type, wanted), slot0);
  }
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction(calleeName);
  caller = module.getFunction(callerName);
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "narrow outgoing stack functions are missing");
  if (!ok) {
    return false;
  }
  const llvm::CallBase *call = findCallTo(*caller, calleeName);
  ok &= expect(call != nullptr, "narrow outgoing stack call disappeared");

  llvm::Argument *r9Arg = nullptr;
  for (llvm::Argument &arg : caller->args()) {
    if (arg.getName() == "R9.arg") {
      r9Arg = &arg;
    }
  }

  if (mode == 0) {
    ok &= expect(summary.RemainingBoundaryNodes == 0,
                 "narrow outgoing stack test left boundary nodes");
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(64) &&
                     callee->getArg(0)->getName() == "stack+8.arg",
                 "narrow outgoing stack callee did not keep its i64 slot");
    ok &= expect(r9Arg != nullptr && r9Arg->getType()->isIntegerTy(32),
                 "caller did not restore the i32 %R9.arg parameter");
    const auto *zext =
        call != nullptr && call->arg_size() == 1
            ? llvm::dyn_cast<llvm::ZExtInst>(call->getArgOperand(0))
            : nullptr;
    ok &= expect(zext != nullptr && zext->getOperand(0) == r9Arg &&
                     zext->getType()->isIntegerTy(64),
                 "narrow stack argument was not passed as zext of %R9.arg");
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*callee, sink);
    ok &= expect(sinkStore != nullptr && callee->arg_size() == 1 &&
                     sinkStore->getValueOperand() == callee->getArg(0),
                 "callee did not read the incoming narrow-passed argument");
  } else if (mode == 1) {
    ok &= expect(callee->arg_size() == 1,
                 "covered narrow stack test lost the callee slot");
    const auto *argument =
        call == nullptr || call->arg_size() != 1
            ? nullptr
            : llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    ok &= expect(argument != nullptr && argument->getZExtValue() == wanted,
                 "later full-width store did not win over the narrow store");
  } else {
    // 偏移不匹配：任何实参都不得是 caller 形参的 zext（旧窄写值），
    // 也不得是 caller 的 %R9.arg 本身。
    bool misused = false;
    if (call != nullptr) {
      for (const llvm::Use &use : call->args()) {
        llvm::Value *arg = use.get();
        if (arg == r9Arg) {
          misused = true;
        }
        if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(arg)) {
          if (llvm::isa<llvm::Argument>(zext->getOperand(0))) {
            misused = true;
          }
        }
      }
    }
    ok &= expect(!misused,
                 "offset-mismatched narrow store was used as the stack arg");
  }
  return ok && verifyOk(
                    module,
                    "module failed verifier after narrow outgoing stack arg");
}

// 正例：4B store i32 同起点写入 8B 栈槽，%R9.arg 经 zext 传入 callee。
bool testNarrowOutgoingStackArgZextPassesR9() {
  return runNarrowOutgoingStackArgCase("interface-narrow-stack-arg",
                                       "narrow_stack_caller",
                                       "narrow_stack_callee", 0);
}

// 负例：窄写之后整宽覆盖 store 必须赢，实参是后写的常量。
bool testNarrowOutgoingStackArgCoveredByLaterStore() {
  return runNarrowOutgoingStackArgCase(
      "interface-narrow-stack-covered", "narrow_covered_caller",
      "narrow_covered_callee", 1);
}

// 负例：窄写在槽中高偏移时不得冒充整槽实参。
bool testNarrowOutgoingStackArgOffsetMismatchNotUsed() {
  return runNarrowOutgoingStackArgCase(
      "interface-narrow-stack-offset", "narrow_offset_caller",
      "narrow_offset_callee", 2);
}

void attachMixedArgumentTestAbi(llvm::Module &module, bool win64) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = win64 ? "__win64_mixed_test" : "__sysv_mixed_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;

  auto addRegisterInput = [&](const std::string &name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = isFloat ? 4 : 1;
    input.MaxSize = 8;
    if (isFloat) {
      input.MetaType = "float";
    }
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name;
    abi.Inputs.push_back(input);
  };
  for (unsigned index = 0; index < 4; ++index) {
    addRegisterInput("XMM" + std::to_string(index) + "_Qa", true);
  }
  if (win64) {
    for (const char *name : {"RCX", "RDX", "R8", "R9"}) {
      addRegisterInput(name, false);
    }
  } else {
    for (const char *name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
      addRegisterInput(name, false);
    }
  }
  addStackInput(abi, "stack", win64 ? 40 : 8, 8, 500);

  auto addOutput = [&](const std::string &name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = isFloat ? 4 : 1;
    output.MaxSize = 8;
    if (isFloat) {
      output.MetaType = "float";
    }
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);
  };
  addOutput("XMM0_Qa", true);
  addOutput("RAX", false);

  auto addKilled = [&](const std::string &name) {
    notdec::bin2llvm::NativeAbiEffect effect;
    effect.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    effect.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    effect.Storage.Name = name;
    abi.Effects.push_back(effect);
  };
  addKilled("RAX");
  for (unsigned index = 0; index < 4; ++index) {
    addKilled("XMM" + std::to_string(index));
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

llvm::Value *stripScalarCastsForTest(llvm::Value *value) {
  while (value != nullptr) {
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      value = cast->getOperand(0);
      continue;
    }
    auto *expr = llvm::dyn_cast<llvm::ConstantExpr>(value);
    if (expr != nullptr && llvm::Instruction::isCast(expr->getOpcode())) {
      value = expr->getOperand(0);
      continue;
    }
    break;
  }
  return value;
}

// Win64 的 int/float 参数共享位置槽：第 N 个整数或浮点参数占第 N 个
// 位置（RCX/XMM0, RDX/XMM1, R8/XMM2, R9/XMM3），第 5 个起统一进栈
// (stack+40+...)。SysV 继续用独立的整数/浮点索引。
bool runMixedArgumentPrototypeCase(const char *moduleName, bool win64) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachMixedArgumentTestAbi(module, win64);

  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  for (unsigned index = 0; index < 4; ++index) {
    createRegisterGlobal(module, "ZMM" + std::to_string(index), zmmType,
                         4608 + 64 * index, 64);
  }
  const std::vector<std::string> integerNames =
      win64 ? std::vector<std::string>{"RCX", "RDX", "R8", "R9"}
            : std::vector<std::string>{"RDI", "RSI", "RDX", "RCX", "R8",
                                       "R9"};
  for (const std::string &name : integerNames) {
    (void)createRegisterGlobal(module, name);
  }
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  const char *externalName = "mixed_typed_external";
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, externalName, module);

  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.FixedArgs = 5;
  prototype.TypedParams = {ValueType::I32, ValueType::Double,
                           ValueType::PointerSized, ValueType::Double,
                           ValueType::I32};
  prototype.TypedReturn = ValueType::I32;
  prototype.MaxReturnRegisters = 1;
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  prototypes[externalName] = prototype;

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_typed_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});

  auto global = [&](llvm::StringRef name) {
    return module.getGlobalVariable(name);
  };
  llvm::Function *partialWrite64 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, zmmType, i64Type, 512, 64);
  auto writeDoubleBits = [&](const char *zmmName, uint64_t bits) {
    builder.CreateCall(partialWrite64,
                       {global(zmmName), llvm::ConstantInt::get(i64Type, bits),
                        llvm::ConstantInt::get(i64Type, 0)});
  };
  constexpr uint64_t double25Bits = 0x4004000000000000ULL;
  constexpr uint64_t double45Bits = 0x4012000000000000ULL;
  if (win64) {
    storeRegister(builder, global("RCX"), llvm::ConstantInt::get(i64Type, 11),
                  "RCX");
    writeDoubleBits("ZMM1", double25Bits);
    storeRegister(builder, global("R8"), llvm::ConstantInt::get(i64Type, 33),
                  "R8");
    writeDoubleBits("ZMM3", double45Bits);
    llvm::Value *stackSlot = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 32),
        "outgoing.stack.arg");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 55), stackSlot);
  } else {
    storeRegister(builder, global("RDI"), llvm::ConstantInt::get(i64Type, 101),
                  "RDI");
    writeDoubleBits("ZMM0", double25Bits);
    storeRegister(builder, global("RSI"), llvm::ConstantInt::get(i64Type, 202),
                  "RSI");
    writeDoubleBits("ZMM1", double45Bits);
    storeRegister(builder, global("RDX"), llvm::ConstantInt::get(i64Type, 303),
                  "RDX");
  }
  builder.CreateCall(external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.ExternalPrototypes = prototypes;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = prototypes;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "mixed argument rewrite left boundary nodes");
  external = module.getFunction(externalName);
  caller = module.getFunction("mixed_typed_caller");
  ok &= expect(external != nullptr && caller != nullptr,
               "mixed argument external/caller is missing");
  if (external == nullptr || caller == nullptr) {
    return false;
  }
  llvm::FunctionType *externalType = external->getFunctionType();
  ok &= expect(externalType->getNumParams() == 5 &&
                   externalType->getReturnType()->isIntegerTy(32),
               "mixed argument external type has the wrong signature");
  if (externalType->getNumParams() == 5) {
    ok &= expect(externalType->getParamType(0)->isIntegerTy(32) &&
                     externalType->getParamType(1)->isDoubleTy() &&
                     externalType->getParamType(2)->isIntegerTy(64) &&
                     externalType->getParamType(3)->isDoubleTy() &&
                     externalType->getParamType(4)->isIntegerTy(32),
                 "mixed argument external parameter types are wrong");
  }

  llvm::CallBase *call = findCallTo(*caller, externalName);
  ok &= expect(call != nullptr, "mixed argument external call disappeared");
  if (call == nullptr) {
    return false;
  }
  ok &= expect(call->arg_size() == 5,
               "mixed argument call does not have five arguments");
  if (call->arg_size() == 5) {
    auto checkIntArg = [&](unsigned index, uint64_t expected) {
      llvm::Value *inner =
          stripScalarCastsForTest(call->getArgOperand(index));
      auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(inner);
      ok &= expect(constant != nullptr &&
                       constant->getZExtValue() == expected,
                   "mixed argument integer call operand has the wrong value");
    };
    auto checkDoubleArg = [&](unsigned index, double expected) {
      llvm::Value *inner =
          stripScalarCastsForTest(call->getArgOperand(index));
      auto *constant = llvm::dyn_cast_or_null<llvm::ConstantFP>(inner);
      ok &= expect(constant != nullptr &&
                       constant->getValueAPF().convertToDouble() == expected,
                   "mixed argument double call operand has the wrong value");
    };
    if (win64) {
      checkIntArg(0, 11);
      checkDoubleArg(1, 2.5);
      checkIntArg(2, 33);
      checkDoubleArg(3, 4.5);
      checkIntArg(4, 55);
    } else {
      checkIntArg(0, 101);
      checkDoubleArg(1, 2.5);
      checkIntArg(2, 202);
      checkDoubleArg(3, 4.5);
      checkIntArg(4, 303);
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after mixed argument test");
}

bool testWin64MixedTypedParamSlots() {
  return runMixedArgumentPrototypeCase("interface-win64-mixed-args", true);
}

bool testSysVMixedTypedParamSlots() {
  return runMixedArgumentPrototypeCase("interface-sysv-mixed-args", false);
}


void attachAArch64TestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__cdecl";
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";

  auto addFloat = [&](const std::string &name) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 1;
    entry.MaxSize = 16;
    entry.MetaType = "float";
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Inputs.push_back(entry);
  };
  auto addIntegerInput = [&](const std::string &name) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 1;
    entry.MaxSize = 8;
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Inputs.push_back(entry);
  };
  for (unsigned index = 0; index < 8; ++index) {
    addFloat("q" + std::to_string(index));
  }
  for (unsigned index = 0; index < 8; ++index) {
    addIntegerInput("x" + std::to_string(index));
  }

  auto addOutput = [&](const std::string &name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 1;
    entry.MaxSize = isFloat ? 16 : 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Outputs.push_back(entry);
  };
  for (unsigned index = 0; index < 4; ++index) {
    addOutput("q" + std::to_string(index), true);
  }
  addOutput("x0", false);
  addOutput("x1", false);

  for (const char *name : {"x29", "x30", "sp"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  for (const char *name : {"x0", "x1", "x8"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// AArch64 ABI storage names refer to narrower views of the widest lifted
// register global: q/d/s/h/b/v<n> -> z<n> (or q<n>), w<n> -> x<n>.
bool testAArch64StorageUnitNameMapping() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aarch64-storage-unit-name", context);
  createRegisterGlobal(module, "z0", llvm::IntegerType::get(context, 256),
                       0x5000, 32);
  createRegisterGlobal(module, "z8", llvm::IntegerType::get(context, 256),
                       0x5100, 32);
  createRegisterGlobal(module, "q2", llvm::IntegerType::get(context, 128),
                       0x5040, 16);
  createRegisterGlobal(module, "x0", llvm::Type::getInt64Ty(context), 0x4000,
                       8);
  auto units = notdec::bin2llvm::collectRegisterUnits(module);
  auto check = [&](const char *abiName, const char *expected) {
    notdec::bin2llvm::NativeAbiStorage storage;
    storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    storage.Name = abiName;
    std::string message =
        std::string("storageUnitName(") + abiName + ") mismatch";
    return expect(notdec::bin2llvm::storageUnitName(storage, units) == expected,
                  message.c_str());
  };
  bool ok = true;
  ok &= check("q0", "z0");
  ok &= check("d8", "z8");
  ok &= check("v0", "z0");
  ok &= check("s2", "q2");
  ok &= check("w0", "x0");
  ok &= check("d3", "d3");
  ok &= expect(notdec::bin2llvm::isSegmentBaseUnit("tpidr_el0"),
               "tpidr_el0 is not a segment base unit");
  ok &= expect(notdec::bin2llvm::isSegmentBaseUnit("tpidrro_el0"),
               "tpidrro_el0 is not a segment base unit");
  return ok;
}

// Built-in __udivti3 returns two i64 registers.  Under the AArch64 ABI they
// are x0/x1 rather than RAX/RDX; the built-in prototype must be mapped
// positionally onto the module ABI's integer output registers.
bool testAArch64Udivti3ReturnsX0X1Pair() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aarch64-udivti3-pair", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *x0 = createRegisterGlobal(module, "x0");
  llvm::GlobalVariable *x1 = createRegisterGlobal(module, "x1");
  llvm::GlobalVariable *x2 = createRegisterGlobal(module, "x2");
  llvm::GlobalVariable *x3 = createRegisterGlobal(module, "x3");
  auto *hiSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_udiv_hi_sink");
  auto *loSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_udiv_lo_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__udivti3", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "call_udivti3", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, x0, llvm::ConstantInt::get(i64Type, 100), "x0");
  storeRegister(builder, x1, llvm::ConstantInt::get(i64Type, 0), "x1");
  storeRegister(builder, x2, llvm::ConstantInt::get(i64Type, 1), "x2");
  storeRegister(builder, x3, llvm::ConstantInt::get(i64Type, 0), "x3");
  builder.CreateCall(external);
  builder.CreateStore(loadRegister(builder, x0, "x0", "udiv.lo"), loSink);
  builder.CreateStore(loadRegister(builder, x1, "x1", "udiv.hi"), hiSink);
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
                 "__udivti3 return is not an x0/x1 pair");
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
    ok &= expect(!hasRegisterLoad(*caller, "x0") &&
                     !hasRegisterLoad(*caller, "x1"),
                 "__udivti3 left an x0/x1 clobber read");
    llvm::CallBase *call = findCallTo(*caller, "__udivti3");
    ok &= expect(call != nullptr, "call_udivti3 does not call __udivti3");
    if (call != nullptr && external != nullptr) {
      ok &= expect(call->getType() == external->getReturnType(),
                   "__udivti3 call site type does not match declaration");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after AArch64 __udivti3 pair test");
}

// AArch64 long double（q0/q1）只使用 z0/z1 的低 128 位时，形参必须是 i128，
// 不能按整个 256 位提升寄存器全局膨胀成 i256，否则调用点只写低 128 位
// 时会被迫补出 z0[128:128] 的 gap_read。
bool testAArch64Low128VectorParamStaysI128() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aarch64-low128-vector-param", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  llvm::GlobalVariable *z0 =
      createRegisterGlobal(module, "z0", zType, 0x5000, 32);
  llvm::GlobalVariable *z1 =
      createRegisterGlobal(module, "z1", zType, 0x5020, 32);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_low128_vector_param_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  auto *i16Type = llvm::Type::getInt16Ty(context);
  llvm::Function *partialRead64 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, z0->getType(), i64Type, 256, 64);
  llvm::Function *partialRead16 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, z0->getType(), i16Type, 256, 16);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, z0->getType(), i128Type, 256, 128);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "aarch64_low128_vector_param_callee", module);
  llvm::IRBuilder<> calleeBuilder(
      llvm::BasicBlock::Create(context, "entry", callee));
  // long double 的高有效位在低 128 位中段有空洞：只读低 64 位和
  // [112:128) 的指数/符号位，使入口被观察位成为稀疏掩码。这种掩码若
  // 不以 128 位为自然宽度收口，就会退回整寄存器 i256 形参。
  llvm::Value *z0Low = calleeBuilder.CreateCall(
      partialRead64,
      {z0, llvm::ConstantInt::get(i64Type, 0)}, "z0.low64");
  llvm::Value *z0High = calleeBuilder.CreateCall(
      partialRead16,
      {z0, llvm::ConstantInt::get(i64Type, 112)}, "z0.high16");
  llvm::Value *z1Low = calleeBuilder.CreateCall(
      partialRead64,
      {z1, llvm::ConstantInt::get(i64Type, 0)}, "z1.low64");
  llvm::Value *z1High = calleeBuilder.CreateCall(
      partialRead16,
      {z1, llvm::ConstantInt::get(i64Type, 112)}, "z1.high16");
  llvm::Value *z0Part = calleeBuilder.CreateAdd(
      z0Low, calleeBuilder.CreateZExt(z0High, i64Type, "z0.high16.wide"),
      "z0.part");
  llvm::Value *z1Part = calleeBuilder.CreateAdd(
      z1Low, calleeBuilder.CreateZExt(z1High, i64Type, "z1.high16.wide"),
      "z1.part");
  llvm::Value *sum = calleeBuilder.CreateAdd(z0Part, z1Part, "z0z1.sum");
  calleeBuilder.CreateStore(sum, sink);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "aarch64_low128_vector_param_caller", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  callerBuilder.CreateCall(
      partialWrite,
      {z0, llvm::ConstantInt::get(i128Type, 11),
       llvm::ConstantInt::get(i64Type, 0)});
  callerBuilder.CreateCall(
      partialWrite,
      {z1, llvm::ConstantInt::get(i128Type, 22),
       llvm::ConstantInt::get(i64Type, 0)});
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  callee = module.getFunction("aarch64_low128_vector_param_callee");
  caller = module.getFunction("aarch64_low128_vector_param_caller");
  z0 = module.getGlobalVariable("z0");
  z1 = module.getGlobalVariable("z1");
  ok &= expect(callee != nullptr && caller != nullptr,
               "AArch64 low128 vector callee/caller is missing");
  if (callee == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(callee->arg_size() == 2,
               "AArch64 low128 vector entry did not become two parameters");
  for (unsigned index = 0; index < callee->arg_size(); ++index) {
    llvm::Type *type = callee->getArg(index)->getType();
    ok &= expect(type->isIntegerTy(128),
                 "AArch64 low128 vector parameter is not i128");
  }
  llvm::CallBase *call =
      findCallTo(*caller, "aarch64_low128_vector_param_callee");
  ok &= expect(call != nullptr,
               "AArch64 low128 vector caller did not keep the callee call");
  if (call != nullptr) {
    ok &= expect(call->arg_size() == 2,
                 "AArch64 low128 vector callsite did not pass two arguments");
    for (unsigned index = 0; index < call->arg_size(); ++index) {
      ok &= expect(call->getArgOperand(index)->getType()->isIntegerTy(128),
                   "AArch64 low128 vector callsite argument is not i128");
    }
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (candidate == nullptr) {
        continue;
      }
      if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
              partial =
                  notdec::bin2llvm::parseNativeRegisterPartialRead(*candidate)) {
        ok &= expect(partial->Global != z0 && partial->Global != z1,
                     "AArch64 low128 vector callsite emitted a gap_read");
      }
      ok &= expect(!candidate->getName().contains("z0.arg.gap_read") &&
                       !candidate->getName().contains("z1.arg.gap_read"),
                   "AArch64 low128 vector callsite emitted a named gap_read");
    }
  }
  ok &= expect(!hasRegisterReadInstruction(*callee, z0) &&
                   !hasRegisterReadInstruction(*callee, z1),
               "AArch64 low128 vector callee kept a register read");
  ok &= expect(!hasRegisterReadInstruction(*caller, z0) &&
                   !hasRegisterReadInstruction(*caller, z1),
               "AArch64 low128 vector caller kept a register read");
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 low128 vector test");
}

void attachAArch64CalleeSavedTestAbi(llvm::Module &module,
                                     const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  auto addInput = [&](const char *name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 1;
    entry.MaxSize = isFloat ? 16 : 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Inputs.push_back(entry);
  };
  for (unsigned index = 0; index < 8; ++index) {
    addInput(("q" + std::to_string(index)).c_str(), true);
    addInput(("x" + std::to_string(index)).c_str(), false);
  }
  auto addOutput = [&](const char *name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 1;
    entry.MaxSize = isFloat ? 16 : 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Outputs.push_back(entry);
  };
  for (unsigned index = 0; index < 4; ++index) {
    addOutput(("q" + std::to_string(index)).c_str(), true);
  }
  addOutput("x0", false);
  addOutput("x1", false);

  for (const char *name : {"d8", "x29", "x30", "sp"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  for (const char *name : {"x0", "x1", "x8"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

void attachWin64CalleeSavedTestAbi(llvm::Module &module,
                                   const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  auto addInput = [&](const char *name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = isFloat ? 4 : 1;
    entry.MaxSize = 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Inputs.push_back(entry);
  };
  for (unsigned index = 0; index < 4; ++index) {
    addInput(("XMM" + std::to_string(index) + "_Qa").c_str(), true);
  }
  for (const char *name : {"RCX", "RDX", "R8", "R9"}) {
    addInput(name, false);
  }
  auto addOutput = [&](const char *name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = isFloat ? 4 : 1;
    entry.MaxSize = 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Outputs.push_back(entry);
  };
  addOutput("XMM0_Qa", true);
  addOutput("RAX", false);
  for (unsigned index = 0; index < 6; ++index) {
    std::string name = "XMM" + std::to_string(index + 6);
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

enum class SubRegCalleeSavedCase {
  DeadSave,
  ObservedSideEffect,
  LowClobber,
};

bool runAArch64D8EscapedFrameDeadSaveCase(SubRegCalleeSavedCase mode) {
  bool observed = mode == SubRegCalleeSavedCase::ObservedSideEffect;
  bool lowClobber = mode == SubRegCalleeSavedCase::LowClobber;
  llvm::LLVMContext context;
  llvm::Module module(
      lowClobber ? "interface-aarch64-d8-clobber"
                 : (observed ? "interface-aarch64-d8-observed"
                             : "interface-aarch64-d8-dead-save"),
      context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CalleeSavedTestAbi(module, "__aarch64_d8_test");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i192Type = llvm::IntegerType::get(context, 192);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  auto *d8Sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_d8_observer");
  (void)createRegisterGlobal(module, "sp", i64Type, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type},
                              false),
      llvm::GlobalValue::ExternalLinkage, "aarch64_d8_escape_sink", module);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      lowClobber ? "aarch64_d8_clobber_callee"
                 : (observed ? "aarch64_d8_observed_callee"
                             : "aarch64_d8_dead_save_callee"),
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "saved.d8.slot");
  llvm::Function *partialRead = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, ptrType, i64Type, 256, 64);
  llvm::Value *d8 = builder.CreateCall(
      partialRead,
      {z8, llvm::ConstantInt::get(i64Type, 0)}, "d8.value");
  builder.CreateStore(d8, slot);
  if (observed) {
    builder.CreateStore(d8, d8Sink);
  }

  llvm::Function *partialWriteHigh =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, ptrType, i192Type, 256, 192);
  builder.CreateCall(partialWriteHigh,
                     {z8, llvm::ConstantInt::get(i192Type, 0),
                      llvm::ConstantInt::get(i64Type, 64)});

  llvm::Function *partialWriteLow =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, ptrType, i64Type, 256, 64);
  if (lowClobber) {
    builder.CreateCall(partialWriteLow,
                       {z8, llvm::ConstantInt::get(i64Type, 0),
                        llvm::ConstantInt::get(i64Type, 0)});
  } else {
    llvm::Value *restored = builder.CreateLoad(i64Type, slot, "d8.restored");
    builder.CreateCall(partialWriteLow,
                       {z8, restored, llvm::ConstantInt::get(i64Type, 0)});
  }

  llvm::Value *base = builder.CreatePtrToInt(frame, i64Type, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  function = module.getFunction(
      lowClobber ? "aarch64_d8_clobber_callee"
                 : (observed ? "aarch64_d8_observed_callee"
                             : "aarch64_d8_dead_save_callee"));
  const auto *z8Facts = demandRegisterFacts(
      demand, function != nullptr ? function->getName() : "", "z8");
  llvm::APInt low64 = llvm::APInt::getLowBitsSet(256, 64);
  bool lowObserved =
      z8Facts != nullptr && z8Facts->EntryObserved.getBitWidth() == 256 &&
      !(z8Facts->EntryObserved & low64).isZero();
  bool lowDemanded =
      z8Facts != nullptr && z8Facts->EntryDemanded.getBitWidth() == 256 &&
      !(z8Facts->EntryDemanded & low64).isZero();
  z8 = module.getGlobalVariable("z8");
  ok &= expect(function != nullptr, "AArch64 d8 callee is missing");
  if (function == nullptr) {
    return false;
  }
  if (mode == SubRegCalleeSavedCase::DeadSave) {
    ok &= expect(function->arg_size() == 0,
                 "dead d8 save created a z8 parameter");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "z8"),
                 "dead d8 save left a z8 register read");
    ok &= expect(z8Facts != nullptr &&
                     (z8Facts->MayUseEntry.getBitWidth() == 0 ||
                      z8Facts->MayUseEntry.isZero()) &&
                     !lowDemanded,
                 "dead d8 save polluted z8 demands");
  } else if (mode == SubRegCalleeSavedCase::ObservedSideEffect) {
    ok &= expect(z8 != nullptr &&
                     (hasRegisterReadInstruction(*function, z8) ||
                      function->arg_size() != 0),
                 "observed d8 use lost its z8 read/parameter");
    ok &= expect(z8Facts != nullptr &&
                     z8Facts->MayUseEntry.getBitWidth() == 256 &&
                     !(z8Facts->MayUseEntry & low64).isZero(),
                 "observed d8 use missing from summary MayUseEntry");
    ok &= expect(lowObserved, "observed d8 use is missing from z8 entry facts");
  } else {
    ok &= expect(lowObserved,
                 "clobbered d8 low bits were treated as a dead save");
  }
  return ok &&
         verifyOk(module, "module failed verifier after AArch64 d8 test");
}

bool runWin64Xmm6EscapedFrameDeadSaveCase(SubRegCalleeSavedCase mode) {
  bool observed = mode == SubRegCalleeSavedCase::ObservedSideEffect;
  bool lowClobber = mode == SubRegCalleeSavedCase::LowClobber;
  llvm::LLVMContext context;
  llvm::Module module(
      lowClobber ? "interface-win64-xmm6-clobber"
                 : (observed ? "interface-win64-xmm6-observed"
                             : "interface-win64-xmm6-dead-save"),
      context);
  module.setDataLayout("e-p:64:64");
  attachWin64CalleeSavedTestAbi(module, "__win64_xmm6_test");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::Type::getInt128Ty(context);
  auto *i384Type = llvm::IntegerType::get(context, 384);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *zmm6 =
      createRegisterGlobal(module, "ZMM6", zmmType, 4608 + 64 * 6, 64);
  auto *xmm6Sink = new llvm::GlobalVariable(
      module, i128Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "win64_xmm6_observer");
  (void)createRegisterGlobal(module, "RSP", i64Type, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type},
                              false),
      llvm::GlobalValue::ExternalLinkage, "win64_xmm6_escape_sink", module);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      lowClobber ? "win64_xmm6_clobber_callee"
                 : (observed ? "win64_xmm6_observed_callee"
                             : "win64_xmm6_dead_save_callee"),
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 96), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 32), "saved.xmm6.slot");
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i128Type, 512, 128);
  llvm::Value *xmm6 = builder.CreateCall(
      partialRead,
      {zmm6, llvm::ConstantInt::get(i64Type, 0)}, "xmm6.value");
  builder.CreateStore(xmm6, slot);
  if (observed) {
    builder.CreateStore(xmm6, xmm6Sink);
  }

  llvm::Function *partialWriteHigh =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, ptrType, i384Type, 512, 384);
  builder.CreateCall(partialWriteHigh,
                     {zmm6, llvm::ConstantInt::get(i384Type, 0),
                      llvm::ConstantInt::get(i64Type, 128)});

  llvm::Function *partialWriteLow =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, ptrType, i128Type, 512, 128);
  if (lowClobber) {
    builder.CreateCall(partialWriteLow,
                       {zmm6, llvm::ConstantInt::get(i128Type, 0),
                        llvm::ConstantInt::get(i64Type, 0)});
  } else {
    llvm::Value *restored =
        builder.CreateLoad(i128Type, slot, "xmm6.restored");
    builder.CreateCall(partialWriteLow,
                       {zmm6, restored, llvm::ConstantInt::get(i64Type, 0)});
  }

  llvm::Value *base = builder.CreatePtrToInt(frame, i64Type, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  function = module.getFunction(
      lowClobber ? "win64_xmm6_clobber_callee"
                 : (observed ? "win64_xmm6_observed_callee"
                             : "win64_xmm6_dead_save_callee"));
  const auto *zmm6Facts = demandRegisterFacts(
      demand, function != nullptr ? function->getName() : "", "ZMM6");
  llvm::APInt low128 = llvm::APInt::getLowBitsSet(512, 128);
  bool lowObserved =
      zmm6Facts != nullptr && zmm6Facts->EntryObserved.getBitWidth() == 512 &&
      !(zmm6Facts->EntryObserved & low128).isZero();
  bool lowDemanded =
      zmm6Facts != nullptr && zmm6Facts->EntryDemanded.getBitWidth() == 512 &&
      !(zmm6Facts->EntryDemanded & low128).isZero();
  zmm6 = module.getGlobalVariable("ZMM6");
  ok &= expect(function != nullptr, "Win64 XMM6 callee is missing");
  if (function == nullptr) {
    return false;
  }
  if (mode == SubRegCalleeSavedCase::DeadSave) {
    ok &= expect(function->arg_size() == 0,
                 "dead XMM6 save created a ZMM6 parameter");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "ZMM6"),
                 "dead XMM6 save left a ZMM6 register read");
    ok &= expect(zmm6Facts != nullptr &&
                     (zmm6Facts->MayUseEntry.getBitWidth() == 0 ||
                      zmm6Facts->MayUseEntry.isZero()) &&
                     !lowDemanded,
                 "dead XMM6 save polluted ZMM6 demands");
  } else if (mode == SubRegCalleeSavedCase::ObservedSideEffect) {
    ok &= expect(zmm6 != nullptr &&
                     (hasRegisterReadInstruction(*function, zmm6) ||
                      function->arg_size() != 0),
                 "observed XMM6 use lost its ZMM6 read/parameter");
    ok &= expect(zmm6Facts != nullptr &&
                     zmm6Facts->MayUseEntry.getBitWidth() == 512 &&
                     !(zmm6Facts->MayUseEntry & low128).isZero(),
                 "observed XMM6 use missing from summary MayUseEntry");
    ok &= expect(lowObserved,
                 "observed XMM6 use is missing from ZMM6 entry facts");
  } else {
    ok &= expect(lowObserved,
                 "clobbered XMM6 low bits were treated as a dead save");
  }
  return ok &&
         verifyOk(module, "module failed verifier after Win64 XMM6 test");
}

// 正例 1：AArch64 逃逸帧保存/恢复 d8（z8 低 64 位），高 192 位被 clobber，
// 死保存不得成为 z8 形参或残留 z8 读；负例：d8 值被真实观察，或低 64 位被
// 改写且未恢复时，不得误判为死保存。
bool testAArch64D8EscapedFrameCalleeSaved() {
  return runAArch64D8EscapedFrameDeadSaveCase(
             SubRegCalleeSavedCase::DeadSave) &&
         runAArch64D8EscapedFrameDeadSaveCase(
             SubRegCalleeSavedCase::ObservedSideEffect) &&
         runAArch64D8EscapedFrameDeadSaveCase(
             SubRegCalleeSavedCase::LowClobber);
}

// 正例 2：Win64 逃逸帧保存/恢复 XMM6（ZMM6 低 128 位），高 384 位被 clobber，
// 死保存不得残留 ZMM6 读；负例：XMM6 值被真实观察，或低 128 位被改写且未
// 恢复时，不得误判为死保存。
bool testWin64Xmm6EscapedFrameCalleeSaved() {
  return runWin64Xmm6EscapedFrameDeadSaveCase(
             SubRegCalleeSavedCase::DeadSave) &&
         runWin64Xmm6EscapedFrameDeadSaveCase(
             SubRegCalleeSavedCase::ObservedSideEffect) &&
         runWin64Xmm6EscapedFrameDeadSaveCase(
             SubRegCalleeSavedCase::LowClobber);
}

void attachAArch64CyclicCalleeSavedInterfaceAbi(
    llvm::Module &module, const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  for (unsigned index = 0; index < 8; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = "x" + std::to_string(index);
    abi.Inputs.push_back(input);
  }
  for (const char *name : {"x0", "x1"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 8;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);
  }
  for (const char *name : {"x23", "x24"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  for (const char *name : {"x0", "x1", "x8"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

const llvm::StoreInst *
findStoreAtFrameOffset(const llvm::Function &function, uint64_t wanted) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
        store->getPointerOperand());
    if (gep == nullptr || gep->getNumOperands() < 2) {
      continue;
    }
    const auto *base = llvm::dyn_cast<llvm::AllocaInst>(
        gep->getPointerOperand());
    if (base == nullptr || !base->hasName() ||
        !base->getName().starts_with("notdec_stack.native")) {
      continue;
    }
    const auto *index =
        llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == wanted) {
      return store;
    }
  }
  return nullptr;
}

void overrideInterfaceSummaryMasks(llvm::Function &function,
                                   llvm::StringRef unitName,
                                   const llvm::APInt &mayUseEntryMask,
                                   const llvm::APInt &mayBeEntryMask,
                                   const llvm::APInt &mayBeDefinedMask) {
  llvm::LLVMContext &context = function.getContext();
  std::vector<llvm::Metadata *> units;
  if (llvm::MDNode *summary =
          function.getMetadata("notdec.register.summary")) {
    for (const llvm::MDOperand &operand : summary->operands()) {
      auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
      if (node == nullptr) {
        continue;
      }
      llvm::StringRef name;
      for (const llvm::MDOperand &field : node->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(field.get());
        if (text != nullptr && text->getString().starts_with("name=")) {
          name = text->getString().drop_front(5);
          break;
        }
      }
      if (name != unitName) {
        units.push_back(node);
      }
    }
  }
  auto booleanField = [](llvm::StringRef name, const llvm::APInt &mask) {
    return (name + (mask.isZero() ? "=false" : "=true")).str();
  };
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "name=" + unitName.str()),
      llvm::MDString::get(context,
                          booleanField("may_use_entry", mayUseEntryMask)),
      llvm::MDString::get(
          context, "may_use_entry_mask=" + maskHex(mayUseEntryMask)),
      llvm::MDString::get(context,
                          booleanField("may_be_entry", mayBeEntryMask)),
      llvm::MDString::get(
          context, "may_be_entry_mask=" + maskHex(mayBeEntryMask)),
      llvm::MDString::get(context,
                          booleanField("may_be_defined", mayBeDefinedMask)),
      llvm::MDString::get(
          context, "may_be_defined_mask=" + maskHex(mayBeDefinedMask)),
      llvm::MDString::get(context, "live_out=false"),
  };
  units.push_back(llvm::MDNode::get(context, fields));
  function.setMetadata("notdec.register.summary",
                       llvm::MDNode::get(context, units));
}

enum class CyclicCalleeSavedInterfaceCase {
  LoopResaveCleanup,
  FrameLoadCycleCleanup,
  MixedConstantRetained,
};

// 逃逸帧循环 callee-saved 保存/恢复链：
// - LoopResaveCleanup 正例：entry 保存 x23 到 frame+160，循环 phi 把
//   x23.entry 与 reload 合并后写回 frame+160；eraseDeadNativeFrameSaves
//   必须清理整条死保存链，最终无 @x23 寄存器读且 verifier 通过。
// - FrameLoadCycleCleanup 正例：循环 load frame+160 经 phi 写回 frame+160，
//   另有一条未被 load 的 frame+168 保存值直接来自 reload；该保存值的
//   frameLoad 到达写证明必须沿 load/phi/store 环回到自身并接受，成功删除
//   frame+168 的死保存。
// - MixedConstantRetained 负例：环路 PHI 混入常量 0（经整型 select 混入，
//   条件来自非寄存器全局，确保后续栈清理不会把它当成纯寄存器 spill 删掉），
//   必须保守保留 frame+160 的循环保存，不能误删。
bool runCyclicCalleeSavedInterfaceCase(CyclicCalleeSavedInterfaceCase mode,
                                       const char *moduleName,
                                       const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedInterfaceAbi(
      module, "__aarch64_cyclic_interface_test");
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  (void)createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  auto *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "cyclic_interface_escape_sink",
      module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "cyclic_interface_loop_condition");
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::Value *entryX23 = nullptr;
  llvm::Value *slot = nullptr;
  llvm::AllocaInst *frame = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Function *partialReadX23 =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, ptrType, i64, 64, 64);
    entryX23 = builder.CreateCall(
        partialReadX23, {x23, builder.getInt64(0)}, "x23.entry");
    frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    slot = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(160)},
                                     "x23.slot");
    builder.CreateStore(entryX23, slot);
    builder.CreateBr(loop);
  }
  {
    llvm::IRBuilder<> builder(loop);
    llvm::PHINode *phi = builder.CreatePHI(i64, 2, "x23.phi");
    if (mode == CyclicCalleeSavedInterfaceCase::MixedConstantRetained) {
      llvm::Value *mixedCondition =
          builder.CreateLoad(i1, loopCondition, "mixed.cond");
      llvm::Value *mixedValue = builder.CreateSelect(
          mixedCondition, llvm::ConstantInt::get(i64, 0), entryX23,
          "x23.mixed");
      builder.CreateStore(phi, slot);
      (void)builder.CreateLoad(i64, slot, "x23.reload");
      phi->addIncoming(entryX23, entry);
      phi->addIncoming(mixedValue, loop);
    } else if (mode ==
               CyclicCalleeSavedInterfaceCase::FrameLoadCycleCleanup) {
      llvm::Value *reload = builder.CreateLoad(i64, slot, "x23.reload");
      builder.CreateStore(phi, slot);
      llvm::Value *slotB = builder.CreateInBoundsGEP(
          i8, frame, {builder.getInt64(168)}, "x23.extra.slot");
      builder.CreateStore(reload, slotB);
      phi->addIncoming(entryX23, entry);
      phi->addIncoming(reload, loop);
    } else {
      builder.CreateStore(phi, slot);
      llvm::Value *reload = builder.CreateLoad(i64, slot, "x23.reload");
      phi->addIncoming(entryX23, entry);
      phi->addIncoming(reload, loop);
    }
    llvm::Value *take =
        builder.CreateLoad(i1, loopCondition, "loop.take");
    builder.CreateCondBr(take, exit, loop);
  }
  {
    llvm::IRBuilder<> builder(exit);
    llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
    llvm::Value *escaped =
        builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
    builder.CreateCall(escapeSink, {escaped});
    builder.CreateRetVoid();
  }

  // 手工构造未做局部 SSA 的逃逸帧循环形态：固定 Phase 1 的 preserved
  // 事实（MayUseEntry=0、MayBeDefined=0）后直接验证 eraseDead 的协同归纳。
  overrideInterfaceSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  overrideInterfaceSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool ok = expect(function != nullptr,
                   "cyclic callee-saved interface function is missing");
  if (function == nullptr) {
    return false;
  }
  if (mode == CyclicCalleeSavedInterfaceCase::LoopResaveCleanup) {
    ok &= expect(!hasRegisterReadInstruction(*function, x23),
                 "cyclic callee-saved loop resave kept an x23 register read");
    ok &= expect(!hasRegisterStore(*function, "x23"),
                 "cyclic callee-saved loop resave kept an x23 register write");
    ok &= expect(findStoreAtFrameOffset(*function, 160) == nullptr,
                 "cyclic callee-saved loop resave kept a dead frame save");
  } else if (mode ==
             CyclicCalleeSavedInterfaceCase::FrameLoadCycleCleanup) {
    ok &= expect(findStoreAtFrameOffset(*function, 168) == nullptr,
                 "cyclic frame-load save chain was not deleted");
  } else {
    ok &= expect(findStoreAtFrameOffset(*function, 160) != nullptr,
                 "constant-mixed cyclic save was deleted conservatively");
  }
  return ok &&
         verifyOk(module, "module failed verifier after cyclic interface test");
}

bool testCyclicCalleeSavedSaveClosureInterface() {
  return runCyclicCalleeSavedInterfaceCase(
             CyclicCalleeSavedInterfaceCase::LoopResaveCleanup,
             "interface-cyclic-loop-resave", "cyclic_loop_resave_callee") &&
         runCyclicCalleeSavedInterfaceCase(
             CyclicCalleeSavedInterfaceCase::FrameLoadCycleCleanup,
             "interface-cyclic-frame-load-cycle",
             "cyclic_frame_load_cycle_callee") &&
         runCyclicCalleeSavedInterfaceCase(
             CyclicCalleeSavedInterfaceCase::MixedConstantRetained,
             "interface-cyclic-mixed-constant",
             "cyclic_mixed_constant_callee");
}

// 正例：i256 @notdec.reg.entry.i256(@z8, 0) 经
// trunc+and(0xffffffff) 与 lshr 32+trunc+shl 32 拼装成 i64 存入逃逸帧槽；
// 负例：把 lshr 32 换成 lshr 64 后实际观察位达到 96 位，超过 d8 低 64 位
// UnaffectedMask，必须保守拒绝死保存识别并保留 z8 读。
bool runAArch64D8BitAssembledInterfaceCase(bool readHighSlice,
                                           const char *moduleName,
                                           const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CalleeSavedTestAbi(module, "__aarch64_d8_interface_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "aarch64_d8_interface_escape_sink",
      module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryZ8 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, z8, zType,
      256, 0, nullptr, "z8.entry");
  llvm::Value *part = builder.CreateLShr(
      entryZ8, llvm::ConstantInt::get(zType, readHighSlice ? 64 : 32),
      "z8.entry.part.shr");
  llvm::Value *low = builder.CreateTrunc(entryZ8, i64, "z8.entry.trunc");
  llvm::Value *wide = builder.CreateAnd(
      low, llvm::ConstantInt::get(i64, 4294967295ULL), "z8.wide");
  llvm::Value *partLow = builder.CreateTrunc(part, i64, "z8.part.trunc");
  llvm::Value *shifted = builder.CreateShl(
      partLow, llvm::ConstantInt::get(i64, 32), "z8.part.shl");
  llvm::Value *assembled =
      builder.CreateOr(wide, shifted, "z8.part.assembled");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  builder.CreateStore(assembled, slot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  overrideInterfaceSummaryMasks(*function, "z8", zero, full, high192);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool ok = expect(function != nullptr,
                   "AArch64 d8 bit-assembled interface function is missing");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "AArch64 d8 bit-assembled interface left boundary nodes");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(function->arg_size() == 0,
               "bit-assembled d8 save created an unexpected z8 parameter");
  if (!readHighSlice) {
    ok &= expect(summary.FallbackRegisterReads == 0,
                 "dead bit-assembled d8 save created fallback register reads");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "z8"),
                 "dead bit-assembled d8 save kept a z8 register read");
  } else {
    ok &= expect(summary.FallbackRegisterReads > 0,
                 "lshr 64 d8 bit-assembled save was not conservatively rejected");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 d8 bit interface");
}

// 接口重写的 And 分支：已证保留 z8 低 64 位的 partial_read 经常量掩码 and
// 后存入逃逸帧，再经同帧 load 存到另一槽；外层保存值本身是帧 load（栈清理
// 不会当 register spill 自动删），只能靠 eraseDeadNativeFrameSaves 的递归
// 纯保留证明删掉，从而真正覆盖 And 递归分支。
bool runAArch64D8AndMaskedFrameResaveInterfaceCase() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aarch64-d8-and-masked-resave", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CalleeSavedTestAbi(module, "__aarch64_d8_interface_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  auto *takeLeft = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_d8_and_masked_take_left");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "aarch64_d8_interface_escape_sink",
      module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "aarch64_d8_and_masked_save", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i64, 256, 64);
  llvm::Value *d8 = builder.CreateCall(
      partialRead, {z8, llvm::ConstantInt::get(i64, 0)}, "d8.partial");
  llvm::Value *maskedLeft = builder.CreateAnd(
      d8, llvm::ConstantInt::get(i64, 4294967295ULL), "d8.masked.left");
  llvm::Value *maskedRight = builder.CreateAnd(
      d8, llvm::ConstantInt::get(i64, 2147483647ULL), "d8.masked.right");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  llvm::Value *condition =
      builder.CreateLoad(i1, takeLeft, "take.left");
  builder.CreateCondBr(condition, left, right);

  builder.SetInsertPoint(left);
  builder.CreateStore(maskedLeft, slot);
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  builder.CreateStore(maskedRight, slot);
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *reloaded = builder.CreateLoad(i64, slot, "d8.reloaded");
  llvm::Value *savedSlot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 24), "saved.d8.outer.slot");
  builder.CreateStore(reloaded, savedSlot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  overrideInterfaceSummaryMasks(*function, "z8", zero, full, high192);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("aarch64_d8_and_masked_save");
  bool ok = expect(function != nullptr,
                   "AArch64 d8 and-masked save function is missing");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "AArch64 d8 and-masked save left boundary nodes");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(findStoreAtFrameOffset(*function, 24) == nullptr,
               "and-masked frame resave was not erased");
  ok &= expect(!hasRegisterReadInstructionNamed(*function, "z8"),
               "and-masked preserved d8 save kept a z8 register read");
  return ok &&
         verifyOk(module,
                  "module failed verifier after and-masked d8 save test");
}

bool testAArch64D8BitAssembledEscapedFrameSave() {
  return runAArch64D8BitAssembledInterfaceCase(
             /*readHighSlice=*/false, "interface-aarch64-d8-bit-dead",
             "aarch64_d8_bit_assembled_dead") &&
         runAArch64D8BitAssembledInterfaceCase(
             /*readHighSlice=*/true, "interface-aarch64-d8-bit-high64",
             "aarch64_d8_bit_assembled_high64") &&
         runAArch64D8AndMaskedFrameResaveInterfaceCase();
}

enum class AArch64D8LoadInterfaceCase {
  DeadTruncLow,
  KeptTruncHighSlice,
  KeptLoopPhiLshr,
};

// 接口重写对直接 load @z8 的宽度感知死保存判据：
// - DeadTruncLow 正例：trunc i256(load i256 @z8) to i64 只观察 d8 低 64 位，
//   在 d8 低 64 位 preserved 时死保存必须被清除且无 @z8 读残留。
// - KeptTruncHighSlice 负例：trunc i256(lshr 64 (load i256 @z8)) to i64
//   实际观察 z8[127:64]，仅低 64 位 preserved 时必须保留帧保存。
// - KeptLoopPhiLshr 负例：入口 i256 @z8 直接进入循环 PHI，PHI 上 lshr 64
//   再 trunc i64 存帧槽；单调 Worklist 推进到固定点后要求观察 z8[127:64]，
//   超出仅低 64 位 preserved 的范围，必须拒绝而不是误删。
bool runAArch64D8LoadInterfaceCase(AArch64D8LoadInterfaceCase mode,
                                   const char *moduleName,
                                   const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CalleeSavedTestAbi(module, "__aarch64_d8_interface_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  auto *branchCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "d8_interface_branch_condition");
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "d8_interface_loop_condition");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "d8_interface_escape_sink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  if (mode == AArch64D8LoadInterfaceCase::DeadTruncLow) {
    llvm::Value *entryZ8 =
        builder.CreateLoad(zType, z8, "z8.entry.load");
    llvm::Value *stored =
        builder.CreateTrunc(entryZ8, i64, "z8.entry.low");
    builder.CreateStore(stored, slot);
    builder.CreateCall(escapeSink, {base});
    builder.CreateRetVoid();
  } else if (mode == AArch64D8LoadInterfaceCase::KeptTruncHighSlice) {
    llvm::BasicBlock *left =
        llvm::BasicBlock::Create(context, "left", function);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(context, "right", function);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", function);
    llvm::Value *entryZ8 =
        builder.CreateLoad(zType, z8, "z8.entry.load");
    llvm::Value *lowVal =
        builder.CreateTrunc(entryZ8, i64, "z8.entry.low");
    llvm::Value *shifted = builder.CreateLShr(
        entryZ8, llvm::ConstantInt::get(zType, 64), "z8.entry.high.shr");
    llvm::Value *highVal =
        builder.CreateTrunc(shifted, i64, "z8.entry.high");
    llvm::Value *take =
        builder.CreateLoad(i1, branchCondition, "branch.take");
    builder.CreateCondBr(take, left, right);

    llvm::IRBuilder<> leftBuilder(left);
    leftBuilder.CreateStore(highVal, slot);
    leftBuilder.CreateBr(merge);

    llvm::IRBuilder<> rightBuilder(right);
    rightBuilder.CreateStore(lowVal, slot);
    rightBuilder.CreateBr(merge);

    llvm::IRBuilder<> mergeBuilder(merge);
    llvm::Value *reloaded =
        mergeBuilder.CreateLoad(i64, slot, "d8.reloaded");
    llvm::Value *outerSlot = mergeBuilder.CreateInBoundsGEP(
        i8, frame, llvm::ConstantInt::get(i64, 24),
        "saved.d8.outer.slot");
    mergeBuilder.CreateStore(reloaded, outerSlot);
    mergeBuilder.CreateCall(escapeSink, {base});
    mergeBuilder.CreateRetVoid();
  } else {
    llvm::BasicBlock *loop =
        llvm::BasicBlock::Create(context, "loop", function);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(context, "right", function);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", function);
    llvm::Value *entryZ8 =
        builder.CreateLoad(zType, z8, "z8.entry.load");
    llvm::Value *low64 =
        builder.CreateTrunc(entryZ8, i64, "z8.entry.low");
    llvm::Value *branchTake =
        builder.CreateLoad(i1, branchCondition, "branch.take");
    builder.CreateCondBr(branchTake, loop, right);

    llvm::IRBuilder<> rightBuilder(right);
    rightBuilder.CreateStore(low64, slot);
    rightBuilder.CreateBr(merge);

    llvm::IRBuilder<> loopBuilder(loop);
    llvm::PHINode *phi =
        loopBuilder.CreatePHI(zType, 2, "z8.loop.phi");
    llvm::Value *shifted = loopBuilder.CreateLShr(
        phi, llvm::ConstantInt::get(zType, 64), "z8.loop.phi.shr");
    llvm::Value *stored =
        loopBuilder.CreateTrunc(shifted, i64, "z8.loop.shifted.low");
    loopBuilder.CreateStore(stored, slot);
    phi->addIncoming(entryZ8, entry);
    phi->addIncoming(shifted, loop);
    llvm::Value *take =
        loopBuilder.CreateLoad(i1, loopCondition, "loop.take");
    loopBuilder.CreateCondBr(take, merge, loop);

    llvm::IRBuilder<> mergeBuilder(merge);
    llvm::Value *reloaded =
        mergeBuilder.CreateLoad(i64, slot, "d8.reloaded");
    llvm::Value *outerSlot = mergeBuilder.CreateInBoundsGEP(
        i8, frame, llvm::ConstantInt::get(i64, 24),
        "saved.d8.outer.slot");
    mergeBuilder.CreateStore(reloaded, outerSlot);
    mergeBuilder.CreateCall(escapeSink, {base});
    mergeBuilder.CreateRetVoid();
  }

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  overrideInterfaceSummaryMasks(*function, "z8", zero, full, high192);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool ok = expect(function != nullptr,
                   "AArch64 d8 load interface function is missing");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "AArch64 d8 load interface left boundary nodes");
  if (function == nullptr) {
    return false;
  }
  if (mode == AArch64D8LoadInterfaceCase::DeadTruncLow) {
    ok &= expect(findStoreAtFrameOffset(*function, 16) == nullptr,
                 "trunc low d8 dead save was not erased");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "z8"),
                 "trunc low d8 dead save kept a z8 register read");
  } else {
    ok &= expect(findStoreAtFrameOffset(*function, 24) != nullptr,
                 "high-slice or cyclic lshr d8 save was mistakenly erased");
    ok &= expect(hasRegisterReadInstructionNamed(*function, "z8"),
                 "high-slice or cyclic lshr d8 save lost its z8 read");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 d8 load test");
}

// 正例：and(partial_read @z8, 0, 128), 0xffffffffffffffff 只观察低 64 位，
// 在 d8 低 64 位 preserved 时应清除逃逸帧上的死保存且无 @z8 读残留。
bool runAArch64D8PartialReadAndMaskInterfaceCase() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aarch64-d8-partial-read-mask", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CalleeSavedTestAbi(module, "__aarch64_d8_interface_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::Type::getInt128Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "d8_partial_mask_escape_sink",
      module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "aarch64_d8_partial_read_mask_save", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i128, 256, 128);
  llvm::Value *raw = builder.CreateCall(
      partialRead, {z8, llvm::ConstantInt::get(i64, 0)}, "z8.partial128");
  llvm::APInt low64Mask(128, 0xffffffffffffffffULL);
  llvm::Value *masked = builder.CreateAnd(
      raw, llvm::ConstantInt::get(i128, low64Mask), "z8.masked64");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  builder.CreateStore(masked, slot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  overrideInterfaceSummaryMasks(*function, "z8", zero, full, high192);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("aarch64_d8_partial_read_mask_save");
  bool ok = expect(function != nullptr,
                   "AArch64 d8 partial-read mask function is missing");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "AArch64 d8 partial-read mask left boundary nodes");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(findStoreAtFrameOffset(*function, 16) == nullptr,
               "and-masked partial_read d8 dead save was not erased");
  ok &= expect(!hasRegisterReadInstructionNamed(*function, "z8"),
               "and-masked partial_read d8 dead save kept a z8 register read");
  return ok &&
         verifyOk(module,
                  "module failed verifier after d8 partial-read mask test");
}

bool testAArch64D8TruncLoadAndPartialReadMaskDeadSaves() {
  return runAArch64D8LoadInterfaceCase(
             AArch64D8LoadInterfaceCase::DeadTruncLow,
             "interface-aarch64-d8-trunc-low",
             "aarch64_d8_trunc_low_dead") &&
         runAArch64D8PartialReadAndMaskInterfaceCase();
}

bool testAArch64D8HighSliceAndLoopLshrSavesKept() {
  return runAArch64D8LoadInterfaceCase(
             AArch64D8LoadInterfaceCase::KeptTruncHighSlice,
             "interface-aarch64-d8-high-slice",
             "aarch64_d8_high_slice_kept") &&
         runAArch64D8LoadInterfaceCase(
             AArch64D8LoadInterfaceCase::KeptLoopPhiLshr,
             "interface-aarch64-d8-loop-lshr",
             "aarch64_d8_loop_lshr_kept");
}

// 40 层（每层两个 select）共享子值的菱形 DAG，所有叶节点都是同一个
// preserved 寄存器 @x23 的 load。旧 Phase 3 递归 DFS 会因 depth>32 拒删，
// 无 depth 上限时随共享节点指数爆炸；共享单调 Worklist 应验证并清除该死
// 保存链、不残留 x23 读，且通过 verifier。
llvm::Value *buildDeepSelectDiamondDagForInterface(
    llvm::IRBuilder<> &builder, llvm::Value *baseA, llvm::Value *baseB,
    const std::vector<llvm::GlobalVariable *> &conditions,
    unsigned layers) {
  llvm::Value *currentA = baseA;
  llvm::Value *currentB = baseB;
  for (unsigned layer = 0; layer < layers; ++layer) {
    llvm::GlobalVariable *condGlobalA = conditions[2 * layer];
    llvm::GlobalVariable *condGlobalB = conditions[2 * layer + 1];
    llvm::Value *condA = builder.CreateLoad(
        condGlobalA->getValueType(), condGlobalA, "interface.diamond.cond.a");
    llvm::Value *condB = builder.CreateLoad(
        condGlobalB->getValueType(), condGlobalB, "interface.diamond.cond.b");
    llvm::Value *nextA =
        builder.CreateSelect(condA, currentA, currentB, "interface.diamond.a");
    llvm::Value *nextB =
        builder.CreateSelect(condB, currentB, currentA, "interface.diamond.b");
    currentA = nextA;
    currentB = nextB;
  }
  return currentA;
}

bool testDeepDiamondCalleeSavedSaveInterface() {
  llvm::LLVMContext context;
  llvm::Module module("interface-deep-diamond-callee-saved", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedInterfaceAbi(
      module, "__aarch64_deep_diamond_interface_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  (void)createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      "deep_diamond_interface_escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "deep_diamond_interface_callee", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, {builder.getInt64(160)}, "x23.slot");
  llvm::Value *entryX23 =
      builder.CreateLoad(i64, x23, "x23.entry.load");
  llvm::Value *low32 = builder.CreateTrunc(entryX23, i32, "x23.low32");
  llvm::Value *lowWide = builder.CreateZExt(low32, i64, "x23.low64");
  std::vector<llvm::GlobalVariable *> conditions;
  for (unsigned index = 0; index < 80; ++index) {
    conditions.push_back(new llvm::GlobalVariable(
        module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "deep_diamond_interface_cond_" + std::to_string(index)));
  }
  llvm::Value *diamond = buildDeepSelectDiamondDagForInterface(
      builder, entryX23, lowWide, conditions, 40);
  builder.CreateStore(diamond, slot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  llvm::Value *escaped =
      builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
  builder.CreateCall(escapeSink, {escaped});
  builder.CreateRetVoid();

  overrideInterfaceSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  overrideInterfaceSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("deep_diamond_interface_callee");
  bool ok = expect(function != nullptr,
                   "deep diamond interface callee is missing");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "deep diamond interface left boundary nodes");
  if (function != nullptr) {
    ok &= expect(findStoreAtFrameOffset(*function, 160) == nullptr,
                 "deep diamond preserved callee-saved dead save was not erased");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "x23"),
                 "deep diamond dead save kept an x23 register read");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after deep diamond interface test");
}

// 负例：select 两个分支分别 load 两个不同但都 preserved 的寄存器 @x23/@x24。
// Phase 3 必须像 Phase 2 一样校验整条子图解析到唯一 GlobalVariable，拒绝
// 误删该帧保存；两个寄存器读与帧槽 store 都应保留。
bool testMixedPreservedRegistersCalleeSavedSaveKept() {
  llvm::LLVMContext context;
  llvm::Module module("interface-mixed-preserved-callee-saved", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedInterfaceAbi(
      module, "__aarch64_mixed_preserved_interface_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  llvm::GlobalVariable *x24 = createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_preserved_interface_cond");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      "mixed_preserved_interface_escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "mixed_preserved_interface_callee", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, {builder.getInt64(160)}, "x23.slot");
  llvm::Value *entryX23 = builder.CreateLoad(i64, x23, "x23.entry.load");
  llvm::Value *entryX24 = builder.CreateLoad(i64, x24, "x24.entry.load");
  llvm::Value *cond =
      builder.CreateLoad(i1, condition, "mixed.preserved.cond");
  llvm::Value *selected = builder.CreateSelect(
      cond, entryX23, entryX24, "mixed.preserved.select");
  builder.CreateStore(selected, slot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  llvm::Value *escaped =
      builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
  builder.CreateCall(escapeSink, {escaped});
  builder.CreateRetVoid();

  overrideInterfaceSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  overrideInterfaceSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("mixed_preserved_interface_callee");
  bool ok = expect(function != nullptr,
                   "mixed preserved interface callee is missing");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "mixed preserved interface left boundary nodes");
  if (function != nullptr) {
    ok &= expect(findStoreAtFrameOffset(*function, 160) != nullptr,
                 "mixed preserved registers were mistakenly erased");
    ok &= expect(hasRegisterReadInstructionNamed(*function, "x23") &&
                     hasRegisterReadInstructionNamed(*function, "x24"),
                 "mixed preserved registers lost their register reads");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after mixed preserved interface test");
}

const llvm::LoadInst *findLoadAtFrameOffset(const llvm::Function &function,
                                            uint64_t wanted) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
        load->getPointerOperand());
    if (gep == nullptr || gep->getNumOperands() < 2) {
      continue;
    }
    const auto *base = llvm::dyn_cast<llvm::AllocaInst>(
        gep->getPointerOperand());
    if (base == nullptr || !base->hasName() ||
        !base->getName().starts_with("notdec_stack.native")) {
      continue;
    }
    const auto *index =
        llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == wanted) {
      return load;
    }
  }
  return nullptr;
}

unsigned countStoresAtFrameOffset(const llvm::Function &function,
                                  uint64_t wanted) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
        store->getPointerOperand());
    if (gep == nullptr || gep->getNumOperands() < 2) {
      continue;
    }
    const auto *base = llvm::dyn_cast<llvm::AllocaInst>(
        gep->getPointerOperand());
    if (base == nullptr || !base->hasName() ||
        !base->getName().starts_with("notdec_stack.native")) {
      continue;
    }
    const auto *index =
        llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == wanted) {
      ++count;
    }
  }
  return count;
}

unsigned countLoadsAtFrameOffset(const llvm::Function &function,
                                 uint64_t wanted) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
        load->getPointerOperand());
    if (gep == nullptr || gep->getNumOperands() < 2) {
      continue;
    }
    const auto *base = llvm::dyn_cast<llvm::AllocaInst>(
        gep->getPointerOperand());
    if (base == nullptr || !base->hasName() ||
        !base->getName().starts_with("notdec_stack.native")) {
      continue;
    }
    const auto *index =
        llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
    if (index != nullptr && index->getZExtValue() == wanted) {
      ++count;
    }
  }
  return count;
}

// 晚期 canary/栈帧清理顺序回归：
// 正例：逃逸帧把 preserved d8（z8 低 64 位）保存到偏移 64；canary 检查块
// 用恢复 load 喂 PHI，fail 冷块再把 PHI 写回偏移 64 并调用 __stack_chk_fail。
// 清理折叠 fail 分支后必须先做一轮化简删除残留在可达块里的死 PHI/恢复 load，
// 再清死保存，最终不可达 fail 块、恢复 load、偏移 64 死保存与 @z8 读都应消失。
// 负例：相同结构，但正常可达返回路径真实 load 偏移 64 并传给外部调用，保存
// store 与 @z8 读不得被误删。
bool runAArch64D8CanaryCleanupOrderCase(bool observedOnReturn,
                                        const char *moduleName,
                                        const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CalleeSavedTestAbi(module, "__aarch64_d8_canary_test");
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64Type, 0, 8);
  auto *guard = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "__stack_chk_guard");
  auto *branchCondition = new llvm::GlobalVariable(
      module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      std::string(moduleName) + ".take_left");
  auto *voidFunctionType = llvm::FunctionType::get(voidType, {}, false);
  llvm::Function *failFunction = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::ExternalLinkage,
      "__stack_chk_fail", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(voidType, {ptrType}, false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {i64Type}, false),
      llvm::GlobalValue::ExternalLinkage,
      std::string(moduleName) + ".escape_sink", module);
  llvm::Function *function = llvm::Function::Create(
      voidFunctionType, llvm::GlobalValue::InternalLinkage, functionName,
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *check =
      llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *fail =
      llvm::BasicBlock::Create(context, "fail", function);
  llvm::BasicBlock *ok =
      llvm::BasicBlock::Create(context, "ok", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::AllocaInst *frame = entryBuilder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 80), nullptr, "notdec_stack.native");
  entryBuilder.CreateCall(keep, {frame});
  llvm::Value *saveSlot = entryBuilder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 64),
      "saved.z8.slot");
  llvm::Value *canarySlot = entryBuilder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 8),
      "saved.canary.slot");
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i64Type, 256, 64);
  llvm::Value *d8 = entryBuilder.CreateCall(
      partialRead, {z8, llvm::ConstantInt::get(i64Type, 0)}, "z8.d8");
  entryBuilder.CreateStore(d8, saveSlot);
  llvm::LoadInst *prologueGuard =
      entryBuilder.CreateLoad(i64Type, guard, "prologue.guard");
  prologueGuard->setAlignment(llvm::Align(1));
  llvm::StoreInst *canaryStore =
      entryBuilder.CreateStore(prologueGuard, canarySlot);
  canaryStore->setAlignment(llvm::Align(1));
  llvm::Value *frameBase =
      entryBuilder.CreatePtrToInt(frame, i64Type, "frame.base");
  entryBuilder.CreateCall(escapeSink, {frameBase});
  llvm::Value *takeLeft =
      entryBuilder.CreateLoad(i1Type, branchCondition, "take.left");
  entryBuilder.CreateCondBr(takeLeft, left, right);

  llvm::IRBuilder<> leftBuilder(left);
  llvm::LoadInst *restored =
      leftBuilder.CreateLoad(i64Type, saveSlot, "z8.restored");
  restored->setAlignment(llvm::Align(1));
  leftBuilder.CreateCall(escapeSink,
                         {llvm::ConstantInt::get(i64Type, 0)});
  leftBuilder.CreateBr(check);

  llvm::IRBuilder<> rightBuilder(right);
  rightBuilder.CreateCall(escapeSink,
                          {llvm::ConstantInt::get(i64Type, 1)});
  rightBuilder.CreateBr(check);

  llvm::IRBuilder<> checkBuilder(check);
  llvm::PHINode *restoredPhi =
      checkBuilder.CreatePHI(i64Type, 2, "restored.phi");
  restoredPhi->addIncoming(restored, left);
  restoredPhi->addIncoming(llvm::ConstantInt::get(i64Type, 0), right);
  llvm::LoadInst *savedCanary =
      checkBuilder.CreateLoad(i64Type, canarySlot, "saved.canary");
  savedCanary->setAlignment(llvm::Align(1));
  llvm::LoadInst *checkGuard =
      checkBuilder.CreateLoad(i64Type, guard, "check.guard");
  checkGuard->setAlignment(llvm::Align(1));
  llvm::Value *canaryEqual =
      checkBuilder.CreateICmpEQ(savedCanary, checkGuard, "canary.equal");
  checkBuilder.CreateCondBr(canaryEqual, ok, fail);

  llvm::IRBuilder<> failBuilder(fail);
  failBuilder.CreateStore(restoredPhi, saveSlot);
  failBuilder.CreateCall(failFunction->getFunctionType(), failFunction, {});
  failBuilder.CreateUnreachable();

  llvm::IRBuilder<> okBuilder(ok);
  if (observedOnReturn) {
    llvm::LoadInst *observed =
        okBuilder.CreateLoad(i64Type, saveSlot, "z8.observed");
    observed->setAlignment(llvm::Align(1));
    okBuilder.CreateCall(escapeSink, {observed});
  }
  okBuilder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  overrideInterfaceSummaryMasks(*function, "z8", zero, full, high192);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool okResult = expect(function != nullptr,
                         "AArch64 d8 canary order function is missing");
  okResult &= expect(summary.RemainingBoundaryNodes == 0,
                     "AArch64 d8 canary order left boundary nodes");
  if (function == nullptr) {
    return false;
  }
  okResult &= expect(!hasCallTo(*function, "__stack_chk_fail"),
                     "canary cleanup kept __stack_chk_fail call");
  bool hasUnreachableBlock = false;
  for (const llvm::BasicBlock &block : *function) {
    if (llvm::isa<llvm::UnreachableInst>(block.getTerminator())) {
      hasUnreachableBlock = true;
    }
  }
  okResult &= expect(!hasUnreachableBlock,
                     "canary cleanup kept unreachable fail block");
  if (!observedOnReturn) {
    okResult &= expect(findStoreAtFrameOffset(*function, 64) == nullptr,
                       "canary-dead z8 frame save was not erased");
    okResult &= expect(findLoadAtFrameOffset(*function, 64) == nullptr,
                       "canary-dead z8 restore load was not erased");
    okResult &= expect(!hasRegisterReadInstructionNamed(*function, "z8"),
                       "canary-dead z8 save kept a z8 register read");
  } else {
    okResult &= expect(findStoreAtFrameOffset(*function, 64) != nullptr,
                       "observed z8 frame save was mistakenly erased");
    okResult &= expect(findLoadAtFrameOffset(*function, 64) != nullptr,
                       "observed z8 frame load was removed");
    okResult &= expect(hasRegisterReadInstructionNamed(*function, "z8"),
                       "observed z8 frame save lost its z8 register read");
  }
  return okResult &&
         verifyOk(module,
                  "module failed verifier after canary cleanup order test");
}

bool testAArch64D8CanaryCleanupDeletesDeadSaveAfterSimplification() {
  return runAArch64D8CanaryCleanupOrderCase(
      /*observedOnReturn=*/false,
      "interface-aarch64-d8-canary-dead-save",
      "aarch64_d8_canary_dead_save_callee");
}

bool testAArch64D8CanaryCleanupKeepsObservedSave() {
  return runAArch64D8CanaryCleanupOrderCase(
      /*observedOnReturn=*/true,
      "interface-aarch64-d8-canary-observed-save",
      "aarch64_d8_canary_observed_save_callee");
}

// 逃逸帧 preserved callee-saved 封闭死保存/恢复环：
// - 正例：入口保存 x23 到 frame+160，循环两块共三条 store 反复把
//   load/phi/or 结果写回 frame+160，全部 load 的正向闭包完全封闭在纯值传输
//   指令与这三条 store 内；eraseDeadNativeFrameSaves 必须原子清除整条死环，
//   最终无 frame+160 store/load、无死 phi 且无 @x23 寄存器读。
// - 负例：相同环路中一条 load 的值被传入外部调用（被观察），单调缩小
//   不动点必须保守踢出对应 store，不能误删帧保存与 @x23 读。
bool runAArch64ClosedPreservedSaveRestoreCycleCase(
    bool observedOnReturn, const char *moduleName, const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedInterfaceAbi(
      module, "__aarch64_closed_cycle_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  (void)createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      std::string(moduleName) + ".escape_sink", module);
  // 负例在 store 与后续 load 之间插入未知副作用调用，阻止
  // InstCombine 做 store-to-load forwarding / 死 store 折叠，确保 3 条
  // store、2 条 load 与 phi 原样留给 eraseDeadNativeFrameSaves 验证。
  llvm::Function *barrier = nullptr;
  if (observedOnReturn) {
    barrier = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
        llvm::GlobalValue::ExternalLinkage,
        std::string(moduleName) + ".barrier", module);
  }
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      std::string(moduleName) + ".loop_condition");
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *latch =
      llvm::BasicBlock::Create(context, "latch", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::Value *entryX23 = nullptr;
  llvm::Value *slot = nullptr;
  llvm::AllocaInst *frame = nullptr;
  llvm::Value *loopReload = nullptr;
  llvm::PHINode *phi = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Function *partialReadX23 =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, ptrType, i64, 64, 64);
    entryX23 = builder.CreateCall(
        partialReadX23, {x23, builder.getInt64(0)}, "x23.entry");
    frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    slot = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(160)},
                                     "x23.slot");
    builder.CreateStore(entryX23, slot);
    if (barrier != nullptr) {
      builder.CreateCall(barrier);
    }
    builder.CreateBr(loop);
  }
  {
    llvm::IRBuilder<> builder(loop);
    phi = builder.CreatePHI(i64, 2, "x23.phi");
    loopReload = builder.CreateLoad(i64, slot, "x23.reload1");
    builder.CreateStore(phi, slot);
    if (barrier != nullptr) {
      builder.CreateCall(barrier);
    }
    llvm::Value *take =
        builder.CreateLoad(i1, loopCondition, "loop.take");
    builder.CreateCondBr(take, latch, exit);
  }
  {
    llvm::IRBuilder<> builder(latch);
    llvm::Value *latchReload =
        builder.CreateLoad(i64, slot, "x23.reload2");
    llvm::Value *combined = builder.CreateOr(
        loopReload, latchReload, "x23.combined");
    builder.CreateStore(combined, slot);
    if (barrier != nullptr) {
      builder.CreateCall(barrier);
    }
    phi->addIncoming(entryX23, entry);
    phi->addIncoming(latchReload, latch);
    builder.CreateBr(loop);
  }
  {
    llvm::IRBuilder<> builder(exit);
    llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
    llvm::Value *escaped =
        builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
    builder.CreateCall(escapeSink, {escaped});
    if (observedOnReturn) {
      builder.CreateCall(escapeSink, {loopReload});
    }
    builder.CreateRetVoid();
  }

  overrideInterfaceSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  overrideInterfaceSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool ok = expect(function != nullptr,
                   "closed preserved save/restore cycle function is missing");
  if (function == nullptr) {
    return false;
  }
  if (!observedOnReturn) {
    ok &= expect(countStoresAtFrameOffset(*function, 160) == 0,
                 "closed preserved save/restore cycle kept a frame store");
    ok &= expect(countLoadsAtFrameOffset(*function, 160) == 0,
                 "closed preserved save/restore cycle kept a frame load");
    bool hasPhi = false;
    for (const llvm::BasicBlock &block : *function) {
      for (const llvm::Instruction &inst : block) {
        if (llvm::isa<llvm::PHINode>(inst)) {
          hasPhi = true;
        }
      }
    }
    ok &= expect(!hasPhi,
                 "closed preserved save/restore cycle kept a dead phi");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "x23"),
                 "closed preserved save/restore cycle kept an x23 read");
  } else {
    ok &= expect(countStoresAtFrameOffset(*function, 160) == 3,
                 "observed save/restore cycle did not keep all 3 frame stores");
    ok &= expect(countLoadsAtFrameOffset(*function, 160) == 2,
                 "observed save/restore cycle did not keep both frame loads");
    unsigned phiCount = 0;
    for (const llvm::BasicBlock &block : *function) {
      for (const llvm::Instruction &inst : block) {
        if (llvm::isa<llvm::PHINode>(inst)) {
          ++phiCount;
        }
      }
    }
    ok &= expect(phiCount == 1,
                 "observed save/restore cycle did not keep its phi");
    const std::string escapeSinkName =
        std::string(moduleName) + ".escape_sink";
    unsigned escapeSinkCalls = 0;
    bool hasPoisonArgument = false;
    for (const llvm::BasicBlock &block : *function) {
      for (const llvm::Instruction &inst : block) {
        const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || call->getCalledFunction() == nullptr ||
            call->getCalledFunction()->getName() != escapeSinkName) {
          continue;
        }
        ++escapeSinkCalls;
        for (const llvm::Use &arg : call->args()) {
          if (arg != nullptr && llvm::isa<llvm::PoisonValue>(arg.get())) {
            hasPoisonArgument = true;
          }
        }
      }
    }
    ok &= expect(escapeSinkCalls == 2,
                 "observed save/restore cycle lost an external call");
    ok &= expect(!hasPoisonArgument,
                 "observed save/restore cycle passed a poison argument to an "
                 "external call");
    ok &= expect(hasRegisterReadInstructionNamed(*function, "x23"),
                 "observed save/restore cycle lost its x23 register read");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after closed cycle interface test");
}

bool testAArch64ClosedPreservedSaveRestoreCycleErased() {
  return runAArch64ClosedPreservedSaveRestoreCycleCase(
      /*observedOnReturn=*/false,
      "interface-aarch64-closed-preserved-cycle",
      "aarch64_closed_preserved_cycle_callee");
}

bool testAArch64ObservedSaveRestoreCycleKept() {
  return runAArch64ClosedPreservedSaveRestoreCycleCase(
      /*observedOnReturn=*/true,
      "interface-aarch64-observed-preserved-cycle",
      "aarch64_observed_preserved_cycle_callee");
}

// 负例：逃逸帧上 [160, 168) 槽位被 ptrtoint 取址（escapedPtrOffsets=160），
// 因此 [160, 168) 的 store 不在封闭环候选集合 S 中；但 [164, 168) 的
// preserved 保存 store 及重叠 load 闭环本身完全满足封闭条件。单调缩小
// 不动点必须因与非 S store 字节重叠而保守踢出 [164, 168) 的 store，不得
// 误删该保存链，且 verifier 通过。
bool testAArch64OverlappingEscapedStorePreventsCycleErase() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aarch64-overlapping-escaped-store", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedInterfaceAbi(
      module, "__aarch64_overlapping_escaped_store_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  (void)createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      "aarch64_overlapping_escaped_store.escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_overlapping_escaped_store.loop_condition");
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "aarch64_overlapping_escaped_store_callee", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::Value *low32 = nullptr;
  llvm::Value *slot160 = nullptr;
  llvm::Value *slot164 = nullptr;
  llvm::AllocaInst *frame = nullptr;
  llvm::PHINode *phi = nullptr;
  llvm::Value *loopReload = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Function *partialReadX23 =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, ptrType, i64, 64, 64);
    llvm::Value *entryX23 = builder.CreateCall(
        partialReadX23, {x23, builder.getInt64(0)}, "x23.entry");
    frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    slot160 = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(160)},
                                        "x23.wide.slot");
    slot164 = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(164)},
                                        "x23.low.slot");
    // [160, 168) 整槽保存，稍后其地址经 ptrtoint 传给外部调用，因此不在 S。
    builder.CreateStore(entryX23, slot160);
    // [164, 168) 保存 preserved x23 低 32 位，若无重叠护栏会被误判为死环。
    low32 = builder.CreateTrunc(entryX23, i32, "x23.low32");
    builder.CreateStore(low32, slot164);
    builder.CreateBr(loop);
  }
  {
    llvm::IRBuilder<> builder(loop);
    phi = builder.CreatePHI(i32, 2, "x23.reload.phi");
    loopReload = builder.CreateLoad(i32, slot164, "x23.reload32");
    builder.CreateStore(phi, slot164);
    llvm::Value *take =
        builder.CreateLoad(i1, loopCondition, "loop.take");
    builder.CreateCondBr(take, loop, exit);
    phi->addIncoming(low32, entry);
    phi->addIncoming(loopReload, loop);
  }
  {
    llvm::IRBuilder<> builder(exit);
    llvm::Value *escaped = builder.CreatePtrToInt(slot160, i64, "slot160.ptr");
    builder.CreateCall(escapeSink, {escaped});
    builder.CreateRetVoid();
  }

  overrideInterfaceSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  overrideInterfaceSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction("aarch64_overlapping_escaped_store_callee");
  bool ok = expect(function != nullptr,
                   "overlapping escaped store function is missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(countStoresAtFrameOffset(*function, 164) == 2,
               "overlapping escaped store dropped a [164, 168) preserved "
               "store");
  ok &= expect(countLoadsAtFrameOffset(*function, 164) == 1,
               "overlapping escaped store dropped its [164, 168) load");
  ok &= expect(countStoresAtFrameOffset(*function, 160) == 1,
               "overlapping escaped store dropped its [160, 168) store");
  ok &= expect(hasRegisterReadInstructionNamed(*function, "x23"),
               "overlapping escaped store lost its x23 register read");
  return ok &&
         verifyOk(module,
                  "module failed verifier after overlapping escaped store "
                  "interface test");
}

// x86-64：已知外部函数 @close 的 TypedReturn=I32，ABI 返回槽仍为 64 位宽。
// 调用点观察完整 64 位 RAX 时应由返回槽零扩展覆盖，不能插入高 32 位
// clobber_read。
bool testI32ExternalReturnDoesNotEmitHigh32ClobberRead() {
  llvm::LLVMContext context;
  llvm::Module module("interface-i32-return-no-high32-clobber", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i64Type = llvm::Type::getInt64Ty(context);

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *close = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "close", module);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(i64Type, {}, false),
      llvm::GlobalValue::InternalLinkage, "call_close_return_rax64", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 3), "RDI");
  builder.CreateCall(close);
  builder.CreateRet(loadRegister(builder, rax, "RAX", "close.ret64"));

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = summary.RemainingBoundaryNodes == 0;
  close = module.getFunction("close");
  caller = module.getFunction("call_close_return_rax64");
  ok &= expect(close != nullptr && caller != nullptr,
               "close declaration/caller is missing");
  if (close == nullptr || caller == nullptr) {
    return false;
  }
  ok &= expect(close->getFunctionType()->getNumParams() == 1 &&
                   close->getFunctionType()->getParamType(0)->isIntegerTy(32) &&
                   close->getReturnType()->isIntegerTy(32),
               "close was not typed as i32(i32)");
  llvm::CallBase *call = findCallTo(*caller, "close");
  ok &= expect(call != nullptr, "close call disappeared");
  if (call != nullptr) {
    ok &= expect(call->getType()->isIntegerTy(32),
                 "close call site did not receive the i32 return value");
  }
  ok &= expect(countLoadsOfGlobal(module, rax) == 0,
               "i32 external return emitted a high-32 RAX clobber_read");
  auto *ret = llvm::dyn_cast<llvm::ReturnInst>(caller->back().getTerminator());
  ok &= expect(ret != nullptr && ret->getReturnValue() != nullptr &&
                   ret->getReturnValue()->getType()->isIntegerTy(64),
               "caller did not return a 64-bit RAX value");
  if (ret != nullptr && ret->getReturnValue() != nullptr && call != nullptr) {
    ok &= expect(valueDerivedFromCall(ret->getReturnValue(), call),
                 "caller ret value is not derived from the close call");
  }
  ok &= expect(!llvm::verifyFunction(*caller, &llvm::errs()),
               "caller failed verifier after i32 external return test");
  return ok && verifyOk(
                   module,
                   "module failed verifier after i32 external return test");
}

// 封闭死保存/恢复环入口护栏的正/负例：
// - 正例：低偏移把 ptrtoint(frame+28) 存入 frame+0，触发 hasUnknownLoad=true
//   但 hasUnknownEscape=false；高位 frame+160 的 preserved x23 封闭死环仍须
//   被清除，同时低偏移局部指针存栈必须保留。
// - 负例：把非常量偏移的帧派生地址传给外部调用，触发 hasUnknownEscape=true；
//   封闭死环清理必须整体保守跳过，保留高位 x23 保存环。
bool runAArch64ClosedCycleFrameEscapeCase(bool localPtrStoreInLowSlot,
                                          const char *moduleName,
                                          const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedInterfaceAbi(
      module, "__aarch64_closed_cycle_escape_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  (void)createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      std::string(moduleName) + ".escape_sink", module);
  // 负例在 store 与后续 load 之间插入未知副作用调用，阻止后续化简做
  // store-to-load forwarding / 死 store 折叠，确保高位保存/恢复环原样留给
  // eraseDeadNativeFrameSaves 验证。
  llvm::Function *barrier = nullptr;
  if (!localPtrStoreInLowSlot) {
    barrier = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
        llvm::GlobalValue::ExternalLinkage,
        std::string(moduleName) + ".barrier", module);
  }
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      std::string(moduleName) + ".loop_condition");
  llvm::GlobalVariable *dynamicOffset = nullptr;
  if (!localPtrStoreInLowSlot) {
    dynamicOffset = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        std::string(moduleName) + ".dynamic_offset");
  }
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *latch =
      llvm::BasicBlock::Create(context, "latch", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::Value *entryX23 = nullptr;
  llvm::Value *slot = nullptr;
  llvm::AllocaInst *frame = nullptr;
  llvm::Value *loopReload = nullptr;
  llvm::PHINode *phi = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Function *partialReadX23 =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, ptrType, i64, 64, 64);
    entryX23 = builder.CreateCall(
        partialReadX23, {x23, builder.getInt64(0)}, "x23.entry");
    frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    slot = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(160)},
                                     "x23.slot");
    builder.CreateStore(entryX23, slot);
    if (localPtrStoreInLowSlot) {
      llvm::Value *localFramePtr = builder.CreateInBoundsGEP(
          i8, frame, {builder.getInt64(28)}, "frame.local.ptr");
      llvm::Value *localFrameInt =
          builder.CreatePtrToInt(localFramePtr, i64, "frame.local.ptr.int");
      llvm::Value *lowSlot = builder.CreateInBoundsGEP(
          i8, frame, {builder.getInt64(0)}, "frame.local.slot");
      builder.CreateStore(localFrameInt, lowSlot);
    }
    if (barrier != nullptr) {
      builder.CreateCall(barrier);
    }
    builder.CreateBr(loop);
  }
  {
    llvm::IRBuilder<> builder(loop);
    phi = builder.CreatePHI(i64, 2, "x23.phi");
    loopReload = builder.CreateLoad(i64, slot, "x23.reload1");
    builder.CreateStore(phi, slot);
    if (barrier != nullptr) {
      builder.CreateCall(barrier);
    }
    llvm::Value *take =
        builder.CreateLoad(i1, loopCondition, "loop.take");
    builder.CreateCondBr(take, latch, exit);
  }
  {
    llvm::IRBuilder<> builder(latch);
    llvm::Value *latchReload =
        builder.CreateLoad(i64, slot, "x23.reload2");
    llvm::Value *combined = builder.CreateOr(
        loopReload, latchReload, "x23.combined");
    builder.CreateStore(combined, slot);
    if (barrier != nullptr) {
      builder.CreateCall(barrier);
    }
    phi->addIncoming(entryX23, entry);
    phi->addIncoming(latchReload, latch);
    builder.CreateBr(loop);
  }
  {
    llvm::IRBuilder<> builder(exit);
    llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
    llvm::Value *escaped = nullptr;
    if (localPtrStoreInLowSlot) {
      escaped = builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
    } else {
      llvm::Value *offset =
          builder.CreateLoad(i64, dynamicOffset, "frame.escape.offset");
      escaped = builder.CreateAdd(base, offset, "frame.escape");
    }
    builder.CreateCall(escapeSink, {escaped});
    builder.CreateRetVoid();
  }

  overrideInterfaceSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  overrideInterfaceSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool ok = expect(function != nullptr,
                   "closed cycle frame escape function is missing");
  if (function == nullptr) {
    return false;
  }
  if (localPtrStoreInLowSlot) {
    ok &= expect(countStoresAtFrameOffset(*function, 160) == 0,
                 "local-ptr low-slot store kept the high dead frame cycle");
    ok &= expect(countLoadsAtFrameOffset(*function, 160) == 0,
                 "local-ptr low-slot store kept the high dead frame loads");
    bool hasPhi = false;
    for (const llvm::BasicBlock &block : *function) {
      for (const llvm::Instruction &inst : block) {
        if (llvm::isa<llvm::PHINode>(inst)) {
          hasPhi = true;
        }
      }
    }
    ok &= expect(!hasPhi,
                 "local-ptr low-slot store kept the high dead phi");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "x23"),
                 "local-ptr low-slot store kept the dead x23 register read");
    const llvm::AllocaInst *frameAlloca = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*function)) {
      const auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
      if (alloca != nullptr && alloca->hasName() &&
          alloca->getName().starts_with("notdec_stack.native")) {
        frameAlloca = alloca;
        break;
      }
    }
    const llvm::StoreInst *lowStore = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*function)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      const auto *ptrToInt =
          llvm::dyn_cast<llvm::PtrToIntInst>(store->getValueOperand());
      if (ptrToInt == nullptr) {
        continue;
      }
      const auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(
          ptrToInt->getPointerOperand());
      if (gep == nullptr || gep->getNumOperands() < 2 ||
          gep->getPointerOperand() != frameAlloca) {
        continue;
      }
      const auto *index =
          llvm::dyn_cast<llvm::ConstantInt>(gep->getOperand(1));
      if (index == nullptr || index->getZExtValue() != 28) {
        continue;
      }
      const llvm::Value *dst = store->getPointerOperand();
      if (dst == frameAlloca) {
        lowStore = store;
        break;
      }
      const auto *slotGep =
          llvm::dyn_cast<llvm::GetElementPtrInst>(dst);
      if (slotGep != nullptr && slotGep->getPointerOperand() == frameAlloca &&
          slotGep->getNumOperands() >= 2) {
        const auto *slotIndex =
            llvm::dyn_cast<llvm::ConstantInt>(slotGep->getOperand(1));
        if (slotIndex != nullptr && slotIndex->getZExtValue() == 0) {
          lowStore = store;
          break;
        }
      }
    }
    ok &= expect(lowStore != nullptr,
                 "local-ptr low-slot store was mistakenly erased");
  } else {
    ok &= expect(countStoresAtFrameOffset(*function, 160) == 3,
                 "unknown escape did not keep all 3 high frame stores");
    ok &= expect(countLoadsAtFrameOffset(*function, 160) == 2,
                 "unknown escape did not keep both high frame loads");
    unsigned phiCount = 0;
    for (const llvm::BasicBlock &block : *function) {
      for (const llvm::Instruction &inst : block) {
        if (llvm::isa<llvm::PHINode>(inst)) {
          ++phiCount;
        }
      }
    }
    ok &= expect(phiCount == 1,
                 "unknown escape did not keep the high frame phi");
    ok &= expect(hasRegisterReadInstructionNamed(*function, "x23"),
                 "unknown escape lost the x23 register read");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after closed cycle frame escape "
                  "test");
}

bool testAArch64ClosedCycleErasedWithLocalFramePtrStoredInLowSlot() {
  return runAArch64ClosedCycleFrameEscapeCase(
      /*localPtrStoreInLowSlot=*/true,
      "interface-aarch64-closed-cycle-local-ptr-low-slot",
      "aarch64_closed_cycle_local_ptr_low_slot_callee");
}

bool testAArch64ClosedCycleKeptWithUnknownEscape() {
  return runAArch64ClosedCycleFrameEscapeCase(
      /*localPtrStoreInLowSlot=*/false,
      "interface-aarch64-closed-cycle-unknown-escape",
      "aarch64_closed_cycle_unknown_escape_callee");
}

// AArch64 split low32/high32 拼装封闭死保存/恢复环（du::FUN_1b610 同构）：
// - 正例：S1/S3 均为 or disjoint (shl (zext hi32), 32), (zext lo32)，S3 的
//   低 32 位支路经 zext -> phi -> trunc(i64 load) 回到 S1；校验 S3 时 S1 只需
//   低 32 位（observedBits=32），Or 必须跳过恒为 0 的高位 Shl，整条环应被擦除。
// - 负例：S1 高位操数混入非 preserved @x0，按 64 位证明 S1 必须被拒绝，并借
//   同槽非候选 store 重叠护栏保住整条保存/恢复环。
void attachAArch64SplitHiLoClosedCycleAbi(llvm::Module &module,
                                          const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  for (unsigned index = 0; index < 8; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = "x" + std::to_string(index);
    abi.Inputs.push_back(input);
  }
  for (const char *name : {"x0", "x1"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 8;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);
  }
  for (const char *name : {"x28"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  for (const char *name : {"x0", "x1", "x8"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

llvm::Value *buildSplitHiLoOrDisjoint(llvm::IRBuilder<> &builder,
                                      llvm::Value *hi32, llvm::Value *lo32,
                                      const char *name) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *hiWide = builder.CreateZExt(hi32, i64, ".hi.wide");
  llvm::Value *hiShifted =
      builder.CreateShl(hiWide, builder.getInt64(32), ".hi.shifted");
  llvm::Value *loWide = builder.CreateZExt(lo32, i64, ".lo.wide");
  llvm::Value *assembled = builder.CreateOr(hiShifted, loWide, name);
  if (auto *disjoint =
          llvm::dyn_cast<llvm::PossiblyDisjointInst>(assembled)) {
    disjoint->setIsDisjoint(true);
  }
  return assembled;
}

bool runAArch64ClosedCycleSplitHiLoOrShlCase(bool nonPreservedHigh,
                                             const char *moduleName,
                                             const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SplitHiLoClosedCycleAbi(
      module, "__aarch64_split_hilo_cycle_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x28 = createRegisterGlobal(module, "x28");
  llvm::GlobalVariable *x0 = createRegisterGlobal(module, "x0");
  (void)createRegisterGlobal(module, "sp");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      std::string(moduleName) + ".escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      std::string(moduleName) + ".loop_condition");
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", function);

  llvm::Value *entryLo32 = nullptr;
  llvm::Value *pureHi32 = nullptr;
  llvm::Value *slot = nullptr;
  llvm::AllocaInst *frame = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Function *partialReadX28 =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, ptrType, i64, 64, 64);
    llvm::Value *entryX28 = builder.CreateCall(
        partialReadX28, {x28, builder.getInt64(0)}, "x28.entry");
    frame = builder.CreateAlloca(llvm::ArrayType::get(i8, 256), nullptr,
                                 "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    slot = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(160)},
                                     "x28.slot");
    entryLo32 = builder.CreateTrunc(entryX28, i32, "x28.lo32");
    llvm::Value *hiShifted =
        builder.CreateLShr(entryX28, builder.getInt64(32), "x28.hi.lshr");
    pureHi32 = builder.CreateTrunc(hiShifted, i32, "x28.hi32");
    llvm::Value *saveHi32 = pureHi32;
    if (nonPreservedHigh) {
      llvm::Function *partialReadX0 =
          notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
              module, ptrType, i64, 64, 64);
      llvm::Value *entryX0 = builder.CreateCall(
          partialReadX0, {x0, builder.getInt64(0)}, "x0.entry");
      llvm::Value *x0Lo32 = builder.CreateTrunc(entryX0, i32, "x0.lo32");
      saveHi32 =
          builder.CreateOr(pureHi32, x0Lo32, "x28.hi32.mixed");
    }
    llvm::Value *saveS1 =
        buildSplitHiLoOrDisjoint(builder, saveHi32, entryLo32, "x28.save.s1");
    builder.CreateStore(saveS1, slot);
    builder.CreateBr(loop);
  }
  {
    llvm::IRBuilder<> builder(loop);
    llvm::PHINode *lowPhi = builder.CreatePHI(i32, 2, "x28.low.phi");
    llvm::Value *reload = builder.CreateLoad(i64, slot, "x28.reload");
    llvm::Value *reloadLo32 =
        builder.CreateTrunc(reload, i32, "x28.reload.lo32");
    llvm::Value *restoreS3 =
        buildSplitHiLoOrDisjoint(builder, pureHi32, lowPhi, "x28.restore.s3");
    builder.CreateStore(restoreS3, slot);
    lowPhi->addIncoming(entryLo32, entry);
    lowPhi->addIncoming(reloadLo32, loop);
    llvm::Value *take =
        builder.CreateLoad(i1, loopCondition, "loop.take");
    builder.CreateCondBr(take, loop, exit);
  }
  {
    llvm::IRBuilder<> builder(exit);
    llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
    llvm::Value *escaped =
        builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
    builder.CreateCall(escapeSink, {escaped});
    builder.CreateRetVoid();
  }

  overrideInterfaceSummaryMasks(*function, "x28", llvm::APInt(64, 0),
                                llvm::APInt::getAllOnes(64),
                                llvm::APInt(64, 0));
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool ok = expect(function != nullptr,
                   "split hi/lo closed cycle function is missing");
  if (function == nullptr) {
    return false;
  }
  if (!nonPreservedHigh) {
    ok &= expect(countStoresAtFrameOffset(*function, 160) == 0,
                 "split hi/lo or-shl closed cycle kept a frame store");
    ok &= expect(countLoadsAtFrameOffset(*function, 160) == 0,
                 "split hi/lo or-shl closed cycle kept a frame load");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "x28"),
                 "split hi/lo or-shl closed cycle kept an x28 register read");
    unsigned phiCount = 0;
    for (const llvm::BasicBlock &block : *function) {
      for (const llvm::Instruction &inst : block) {
        if (llvm::isa<llvm::PHINode>(inst)) {
          ++phiCount;
        }
      }
    }
    ok &= expect(phiCount == 0,
                 "split hi/lo or-shl closed cycle kept a dead phi");
    const std::string escapeSinkName =
        std::string(moduleName) + ".escape_sink";
    unsigned escapeSinkCalls = 0;
    for (const llvm::BasicBlock &block : *function) {
      for (const llvm::Instruction &inst : block) {
        const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call != nullptr && call->getCalledFunction() != nullptr &&
            call->getCalledFunction()->getName() == escapeSinkName) {
          ++escapeSinkCalls;
        }
      }
    }
    ok &= expect(escapeSinkCalls == 1,
                 "split hi/lo or-shl closed cycle lost the escape sink call");
  } else {
    ok &= expect(countStoresAtFrameOffset(*function, 160) == 2,
                 "non-preserved high half dropped a split hi/lo frame store");
    ok &= expect(countLoadsAtFrameOffset(*function, 160) == 1,
                 "non-preserved high half dropped the split hi/lo frame load");
    ok &= expect(hasRegisterReadInstructionNamed(*function, "x28"),
                 "non-preserved high half lost its x28 register read");
    ok &= expect(hasRegisterReadInstructionNamed(*function, "x0"),
                 "non-preserved high half lost its x0 register read");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after split hi/lo or-shl cycle "
                  "interface test");
}

bool testAArch64ClosedCycleSplitHiLoOrShlErased() {
  return runAArch64ClosedCycleSplitHiLoOrShlCase(
      /*nonPreservedHigh=*/false,
      "interface-aarch64-split-hilo-or-shl-erased",
      "aarch64_split_hilo_or_shl_erased_callee");
}

bool testAArch64ClosedCycleSplitHiLoOrShlNonPreservedHiKept() {
  return runAArch64ClosedCycleSplitHiLoOrShlCase(
      /*nonPreservedHigh=*/true,
      "interface-aarch64-split-hilo-or-shl-non-preserved-hi",
      "aarch64_split_hilo_or_shl_non_preserved_hi_callee");
}

// 直接驱动 CalleeSavedSaveAnalysis 的 Or/Shl 护栏：
// - shift=32 且 observedBits=32 时高位 Shl 的低 32 位恒零，允许跳过（基线）；
// - shift=64 >= operandWidth 在 LLVM IR 中是 poison，绝不能被当成 0 跳过；
// - nsw 一律不跳过；nuw 仅当操作数是 zext 且 srcBitWidth + shift <= width
//   （数学上保证永不溢出）时才允许跳过。
bool runCalleeSavedOrShlGuardCase(const char *name, unsigned shiftAmount,
                                  bool noSignedWrap, bool noUnsignedWrap,
                                  bool highIsZExt, unsigned highSrcWidth,
                                  bool expectProven) {
  llvm::LLVMContext context;
  llvm::Module module(name, context);
  module.setDataLayout("e-p:64:64");
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *highArgType =
      highIsZExt ? static_cast<llvm::Type *>(
                       llvm::IntegerType::get(context, highSrcWidth))
                 : static_cast<llvm::Type *>(i64);
  llvm::GlobalVariable *x28 = createRegisterGlobal(module, "x28");
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(i32, {highArgType, i32}, false),
      llvm::GlobalValue::ExternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *highArg = function->getArg(0);
  llvm::Value *lowArg = function->getArg(1);
  llvm::Value *highWide =
      highIsZExt ? builder.CreateZExt(highArg, i64, "high.wide") : highArg;
  llvm::Value *shiftedValue =
      builder.CreateShl(highWide, builder.getInt64(shiftAmount),
                        "high.shifted");
  auto *shifted = llvm::cast<llvm::BinaryOperator>(shiftedValue);
  if (noSignedWrap) {
    shifted->setHasNoSignedWrap(true);
  }
  if (noUnsignedWrap) {
    shifted->setHasNoUnsignedWrap(true);
  }
  llvm::Value *lowWide = builder.CreateZExt(lowArg, i64, "low.wide");
  llvm::Value *combined = builder.CreateOr(shifted, lowWide, "combined");
  llvm::Value *root = builder.CreateTrunc(combined, i32, "observed.low32");
  builder.CreateRet(root);

  auto matchLeaf = [&](llvm::Value *value, unsigned)
      -> notdec::bin2llvm::CalleeSavedLeafMatch {
    if (value == highArg || value == lowArg) {
      return {notdec::bin2llvm::CalleeSavedLeafMatchKind::ValidLeaf, x28};
    }
    return {notdec::bin2llvm::CalleeSavedLeafMatchKind::NotALeaf, nullptr};
  };
  auto noFrameLoad = [](llvm::LoadInst &,
                        llvm::SmallVectorImpl<llvm::StoreInst *> &) {
    return false;
  };
  llvm::GlobalVariable *proven =
      notdec::bin2llvm::provePreservedCalleeSavedSaveGlobal(root, matchLeaf,
                                                            noFrameLoad);
  bool ok = expect((proven != nullptr) == expectProven,
                   "callee-saved Or/Shl guard case returned wrong proof");
  return ok &&
         verifyOk(module,
                  "module failed verifier after callee-saved Or/Shl guard "
                  "case");
}

bool testCalleeSavedSaveAnalysisOrShlGuard() {
  bool ok = true;
  ok &= runCalleeSavedOrShlGuardCase(
      "callee-saved-or-shl-baseline", /*shiftAmount=*/32,
      /*noSignedWrap=*/false, /*noUnsignedWrap=*/false,
      /*highIsZExt=*/true, /*highSrcWidth=*/32, /*expectProven=*/true);
  ok &= runCalleeSavedOrShlGuardCase(
      "callee-saved-or-shl-overwide", /*shiftAmount=*/64,
      /*noSignedWrap=*/false, /*noUnsignedWrap=*/false,
      /*highIsZExt=*/true, /*highSrcWidth=*/32, /*expectProven=*/false);
  ok &= runCalleeSavedOrShlGuardCase(
      "callee-saved-or-shl-nsw", /*shiftAmount=*/32,
      /*noSignedWrap=*/true, /*noUnsignedWrap=*/false,
      /*highIsZExt=*/true, /*highSrcWidth=*/32, /*expectProven=*/false);
  ok &= runCalleeSavedOrShlGuardCase(
      "callee-saved-or-shl-nuw-zext-safe", /*shiftAmount=*/32,
      /*noSignedWrap=*/false, /*noUnsignedWrap=*/true,
      /*highIsZExt=*/true, /*highSrcWidth=*/32, /*expectProven=*/true);
  ok &= runCalleeSavedOrShlGuardCase(
      "callee-saved-or-shl-nuw-non-zext", /*shiftAmount=*/32,
      /*noSignedWrap=*/false, /*noUnsignedWrap=*/true,
      /*highIsZExt=*/false, /*highSrcWidth=*/64, /*expectProven=*/false);
  ok &= runCalleeSavedOrShlGuardCase(
      "callee-saved-or-shl-nuw-zext-overflow", /*shiftAmount=*/40,
      /*noSignedWrap=*/false, /*noUnsignedWrap=*/true,
      /*highIsZExt=*/true, /*highSrcWidth=*/32, /*expectProven=*/false);
  return ok;
}

// AArch64 传出栈实参测试 ABI：sp 为栈指针，StackShift=0（caller 帧槽
// stack+8 直接对应 notdec_stack.native+8）；x0..x7 为整数输入，x5 是
// caller-saved（不在 Unaffected 中）；x29/x30/sp 为 Unaffected。
void attachAArch64OutgoingStackTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__aarch64_outgoing_stack_test";
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  abi.StackShift = 0;

  for (unsigned index = 0; index < 8; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = "x" + std::to_string(index);
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry stackInput;
  stackInput.MinSize = 1;
  stackInput.MaxSize = 64;
  stackInput.Align = 8;
  stackInput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Stack;
  stackInput.Storage.Space = "stack";
  stackInput.Storage.Offset = 8;
  abi.Inputs.push_back(stackInput);

  for (unsigned index = 0; index < 4; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 16;
    output.MetaType = "float";
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = "q" + std::to_string(index);
    abi.Outputs.push_back(output);
  }
  for (const char *name : {"x0", "x1"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 8;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);
  }
  for (const char *name : {"x29", "x30", "sp"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  for (const char *name : {"x0", "x1", "x8"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// AArch64 caller-saved 窄入口读存进传出栈实参槽：
// wrapper 以 partial_read(@x5, 0, 32) 读 w5 并直接 store 到
// notdec_stack.native+8（wrapper 内没有 load 该槽），随后调用读该栈槽的
// 内部 callee；caller 写 x5 后调 wrapper。该槽不是“无人读的死保存槽”，
// 必须记 MayUseEntry 并把 wrapper 恢复成 i32 x5.arg 形参、无 @x5 残留读。
bool testAArch64CallerSavedPartialReadToOutgoingStackArgBecomesParam() {
  llvm::LLVMContext context;
  llvm::Module module("interface-aarch64-x5-outgoing-stack-arg", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64OutgoingStackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x5 = createRegisterGlobal(module, "x5");
  llvm::GlobalVariable *sp = createRegisterGlobal(module, "sp");
  (void)createRegisterGlobal(module, "x0");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_x5_stack_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "aarch64_x5_stack_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *calleeSp = loadRegister(builder, sp, "sp", "sp.entry");
    llvm::Value *address = builder.CreateAdd(
        calleeSp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.address");
    llvm::Value *pointer = builder.CreateIntToPtr(address, ptrType);
    llvm::Value *argument =
        builder.CreateLoad(i64Type, pointer, "stack.arg.load");
    builder.CreateStore(argument, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *wrapper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "aarch64_x5_stack_wrapper", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapper));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Function *partialRead =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, x5->getType(), i32Type, 64, 32);
    llvm::Value *w5 = builder.CreateCall(
        partialRead, {x5, llvm::ConstantInt::get(i64Type, 0)}, "w5");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 8), "outgoing.slot");
    builder.CreateStore(w5, slot);
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "aarch64_x5_stack_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, x5,
                  llvm::ConstantInt::get(i64Type, 0x12345678), "x5");
    builder.CreateCall(wrapper);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("aarch64_x5_stack_callee");
  wrapper = module.getFunction("aarch64_x5_stack_wrapper");
  caller = module.getFunction("aarch64_x5_stack_caller");
  bool ok = expect(callee != nullptr && wrapper != nullptr && caller != nullptr,
                   "AArch64 caller-saved stack arg functions are missing");
  if (!ok) {
    return false;
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "AArch64 caller-saved stack arg test left boundary nodes");

  ok &= expect(callee->arg_size() == 1,
               "AArch64 stack callee did not recover one stack parameter");
  if (callee->arg_size() == 1) {
    llvm::Argument *argument = callee->getArg(0);
    ok &= expect(argument->getType()->isIntegerTy(64) &&
                     argument->getName() == "stack+8.arg",
                 "AArch64 stack callee parameter is not i64 stack+8.arg");
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*callee, sink);
    ok &= expect(sinkStore != nullptr &&
                     sinkStore->getValueOperand() == argument,
                 "AArch64 stack callee did not read its stack parameter");
  }

  ok &= expect(wrapper->arg_size() == 1,
               "AArch64 wrapper did not recover the x5 parameter");
  if (wrapper->arg_size() == 1) {
    llvm::Argument *argument = wrapper->getArg(0);
    ok &= expect(argument->getType()->isIntegerTy(32) &&
                     argument->getName() == "x5.arg",
                 "AArch64 wrapper parameter is not i32 x5.arg");
  }
  ok &= expect(!functionHasRegisterRead(*wrapper, x5) &&
                   !hasRegisterLoad(*wrapper, "x5") &&
                   countPartialReadCalls(*wrapper, x5, 0, 32) == 0,
               "AArch64 wrapper kept an @x5 register read");
  const llvm::CallBase *wrapperToCallee =
      findCallTo(*wrapper, "aarch64_x5_stack_callee");
  ok &= expect(wrapperToCallee != nullptr &&
                   wrapperToCallee->arg_size() == 1 &&
                   wrapperToCallee->getArgOperand(0)->getType()->isIntegerTy(
                       64),
               "AArch64 wrapper did not pass an i64 outgoing stack argument");
  const llvm::CallBase *callerToWrapper =
      findCallTo(*caller, "aarch64_x5_stack_wrapper");
  ok &= expect(callerToWrapper != nullptr &&
                   callerToWrapper->arg_size() == 1 &&
                   callerToWrapper->getArgOperand(0)->getType()->isIntegerTy(
                       32),
               "AArch64 caller did not pass an i32 argument to wrapper");
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 caller-saved stack "
                  "arg test");
}

bool runFpcrReadInterfaceCase(bool sound) {
  llvm::LLVMContext context;
  llvm::Module module(sound ? "interface-fpcr-read-sound"
                            : "interface-fpcr-read",
                      context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fpcr_read_interface_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *reader = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "read_fpcr", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", reader);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *full = loadRegister(builder, fpcr, "fpcr", "fpcr.full");
  llvm::Value *bit0 = builder.CreateAnd(
      full, llvm::ConstantInt::get(i64Type, 1), "fpcr.bit0");
  llvm::Value *shifted = builder.CreateLShr(
      full, llvm::ConstantInt::get(i64Type, 22), "fpcr.lshr22");
  llvm::Value *bits22 = builder.CreateAnd(
      shifted, llvm::ConstantInt::get(i64Type, 3), "fpcr.bits22");
  llvm::Value *selected = builder.CreateOr(bit0, bits22, "fpcr.selected");
  builder.CreateStore(selected, sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions options;
  options.Sound = sound;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module, options);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "fpcr read left boundary nodes");
  ok &= expect(module.getGlobalVariable("fpcr") == nullptr,
               "fpcr register global survived interface rewrite");
  reader = module.getFunction("read_fpcr");
  ok &= expect(reader != nullptr, "read_fpcr function is missing");
  if (reader != nullptr) {
    ok &= expect(reader->arg_size() == 0,
                 "fpcr read incorrectly created a function parameter");
    ok &= expect(reader->getReturnType()->isVoidTy(),
                 "fpcr read incorrectly created a return slot");
    ok &= expect(!hasRegisterLoad(*reader, "fpcr") &&
                     !hasPartialReadCall(*reader),
                 "fpcr register read remained after interface rewrite");
    ok &= expect(hasCallTo(*reader, "notdec.sysreg.read.fpcr"),
                 "sysreg read.fpcr call disappeared");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after fpcr read interface test");
}

bool runFpcrWriteInterfaceCase(bool sound) {
  llvm::LLVMContext context;
  llvm::Module module(sound ? "interface-fpcr-write-sound"
                            : "interface-fpcr-write",
                      context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *x0 = createRegisterGlobal(module, "x0");
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *writer = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "write_fpcr", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", writer);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *incoming = loadRegister(builder, x0, "x0", "x0.in");
  storeRegister(builder, fpcr, incoming, "fpcr");
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions options;
  options.Sound = sound;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module, options);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "fpcr write left boundary nodes");
  ok &= expect(module.getGlobalVariable("fpcr") == nullptr,
               "fpcr register global survived interface rewrite");
  writer = module.getFunction("write_fpcr");
  ok &= expect(writer != nullptr, "write_fpcr function is missing");
  if (writer != nullptr) {
    ok &= expect(writer->arg_size() == 1 &&
                     writer->getArg(0)->getType()->isIntegerTy(64),
                 "x0 written to fpcr did not become an i64 parameter");
    ok &= expect(!hasRegisterLoad(*writer, "x0"),
                 "x0 register read remained after interface rewrite");
    llvm::CallBase *writeCall =
        findCallTo(*writer, "notdec.sysreg.write.fpcr");
    ok &= expect(writeCall != nullptr && writeCall->arg_size() == 1,
                 "notdec.sysreg.write.fpcr call was dropped");
    if (writeCall != nullptr && writer->arg_size() == 1) {
      ok &= expect(writeCall->getArgOperand(0) == writer->getArg(0),
                   "sysreg write.fpcr does not pass the x0 parameter");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after fpcr write interface test");
}

bool runEarlyCSEPassOnFunction(llvm::Function &function) {
  llvm::LoopAnalysisManager loopAnalysis;
  llvm::FunctionAnalysisManager functionAnalysis;
  llvm::CGSCCAnalysisManager cgsccAnalysis;
  llvm::ModuleAnalysisManager moduleAnalysis;
  llvm::PassBuilder builder;
  builder.registerModuleAnalyses(moduleAnalysis);
  builder.registerCGSCCAnalyses(cgsccAnalysis);
  builder.registerFunctionAnalyses(functionAnalysis);
  builder.registerLoopAnalyses(loopAnalysis);
  builder.crossRegisterProxies(loopAnalysis, functionAnalysis, cgsccAnalysis,
                               moduleAnalysis);
  llvm::FunctionPassManager passes;
  passes.addPass(llvm::EarlyCSEPass());
  passes.run(function, functionAnalysis);
  return true;
}

unsigned countCallsToName(llvm::Function &function, llvm::StringRef name) {
  unsigned count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == name) {
      ++count;
    }
  }
  return count;
}

bool testFpcrReadAcrossFesetroundNotCSE() {
  llvm::LLVMContext context;
  llvm::Module module("interface-fpcr-fesetround", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fpcr_fesetround_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *fesetround = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "fesetround", module);
  llvm::Function *reader = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "read_fpcr_around_fesetround", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", reader);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *first = loadRegister(builder, fpcr, "fpcr", "fpcr.first");
  builder.CreateCall(fesetround);
  llvm::Value *second = loadRegister(builder, fpcr, "fpcr", "fpcr.second");
  llvm::Value *combined = builder.CreateXor(first, second, "fpcr.xor");
  builder.CreateStore(combined, sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "fpcr fesetround test left boundary nodes");
  ok &= expect(module.getGlobalVariable("fpcr") == nullptr,
               "fpcr register global survived interface rewrite");
  reader = module.getFunction("read_fpcr_around_fesetround");
  ok &= expect(reader != nullptr,
               "read_fpcr_around_fesetround function is missing");
  if (reader != nullptr) {
    runEarlyCSEPassOnFunction(*reader);
    unsigned readCalls = 0;
    for (llvm::Instruction &inst : llvm::instructions(*reader)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName() ==
              "notdec.sysreg.read.fpcr") {
        ++readCalls;
      }
    }
    ok &= expect(readCalls == 2,
                 "fpcr reads around fesetround were CSE-merged or dropped");
    ok &= expect(findCallTo(*reader, "fesetround") != nullptr,
                 "fesetround call disappeared");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after fpcr fesetround test");
}

bool testFpcrReadAcrossWriteNotCSE() {
  llvm::LLVMContext context;
  llvm::Module module("interface-fpcr-write-read", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64TestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fpcr_write_read_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *reader = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "read_fpcr_around_write", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", reader);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *first = loadRegister(builder, fpcr, "fpcr", "fpcr.first");
  storeRegister(builder, fpcr, llvm::ConstantInt::get(i64Type, 0x400000),
                "fpcr");
  llvm::Value *second = loadRegister(builder, fpcr, "fpcr", "fpcr.second");
  llvm::Value *combined = builder.CreateXor(first, second, "fpcr.xor");
  builder.CreateStore(combined, sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  reader = module.getFunction("read_fpcr_around_write");
  bool ok = expect(reader != nullptr,
                   "read_fpcr_around_write function is missing");
  ok &= expect(module.getGlobalVariable("fpcr") == nullptr,
               "fpcr register global survived interface rewrite");
  if (reader != nullptr) {
    ok &= expect(countCallsToName(*reader, "notdec.sysreg.read.fpcr") == 2,
                 "fpcr reads around write were not both materialized");
    runEarlyCSEPassOnFunction(*reader);
    ok &= expect(countCallsToName(*reader, "notdec.sysreg.read.fpcr") == 2,
                 "fpcr reads across sysreg write were CSE-merged");
    ok &= expect(
        findCallTo(*reader, "notdec.sysreg.write.fpcr") != nullptr,
        "sysreg write.fpcr call disappeared");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after fpcr write-read test");
}

bool testFpcrFinalCleanupDeadReadLiveWrite() {
  llvm::LLVMContext context;
  llvm::Module module("interface-fpcr-final-cleanup", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Function *read = notdec::bin2llvm::getOrInsertNativeSysRegReadIntrinsic(
      module, "fpcr", i64Type);
  llvm::Function *write =
      notdec::bin2llvm::getOrInsertNativeSysRegWriteIntrinsic(
          module, "fpcr", i64Type);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *user = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "fpcr_cleanup_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(read);
  builder.CreateCall(write,
                     {llvm::ConstantInt::get(i64Type, 0x400000)});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  bool ok = expect(
      findCallTo(*user, "notdec.sysreg.read.fpcr") == nullptr,
      "dead notdec.sysreg.read.fpcr call survived final cleanup");
  ok &= expect(module.getFunction("notdec.sysreg.read.fpcr") == nullptr,
               "unused notdec.sysreg.read.fpcr declaration survived cleanup");
  ok &= expect(findCallTo(*user, "notdec.sysreg.write.fpcr") != nullptr,
               "notdec.sysreg.write.fpcr call was removed by cleanup");
  ok &= expect(module.getFunction("notdec.sysreg.write.fpcr") != nullptr,
               "used notdec.sysreg.write.fpcr declaration was removed");
  return ok &&
         verifyOk(module,
                  "module failed verifier after fpcr final cleanup test");
}

bool testFloatingPointControlRegistersEndToEnd() {
  bool ok = true;
  ok &= runFpcrReadInterfaceCase(/*sound=*/false);
  ok &= runFpcrReadInterfaceCase(/*sound=*/true);
  ok &= runFpcrWriteInterfaceCase(/*sound=*/false);
  ok &= runFpcrWriteInterfaceCase(/*sound=*/true);
  ok &= testFpcrReadAcrossFesetroundNotCSE();
  ok &= testFpcrReadAcrossWriteNotCSE();
  ok &= testFpcrFinalCleanupDeadReadLiveWrite();
  return ok;
}

// Local-SSA boundary evidence ordering must follow module global order (the
// register creation order), not pointer-keyed std::set/std::map order.
bool testDeterministicLocalBoundaryOrder() {
  llvm::LLVMContext context;
  llvm::Module module("interface-deterministic-boundary-order", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");

  // Reorder module globals so pointer order (creation order) differs from
  // module global order: [rcx, rdx, rsi, rdi].
  module.removeGlobalVariable(rcx);
  module.insertGlobalVariable(rdi->getIterator(), rcx);
  module.removeGlobalVariable(rdx);
  module.insertGlobalVariable(rdi->getIterator(), rdx);
  module.removeGlobalVariable(rsi);
  module.insertGlobalVariable(rdi->getIterator(), rsi);

  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {},
                                           false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "fread", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "boundary_order_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("boundary_order_caller");
  std::vector<llvm::GlobalVariable *> callInGlobals;
  if (caller != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (info &&
          info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn) {
        callInGlobals.push_back(info->Global);
      }
    }
  }
  const std::vector<llvm::GlobalVariable *> expected{rcx, rdx, rsi, rdi};
  return expect(caller != nullptr, "boundary order caller disappeared") &&
         expect(callInGlobals == expected,
                "call_in evidence order is not module global order") &&
         verifyOk(module,
                  "module failed verifier after boundary order test");
}

bool runDeadInterfaceSimplify(llvm::Module &module) {
  llvm::LoopAnalysisManager loopAnalysis;
  llvm::FunctionAnalysisManager functionAnalysis;
  llvm::CGSCCAnalysisManager cgsccAnalysis;
  llvm::ModuleAnalysisManager moduleAnalysis;
  llvm::PassBuilder builder;
  builder.registerModuleAnalyses(moduleAnalysis);
  builder.registerCGSCCAnalyses(cgsccAnalysis);
  builder.registerFunctionAnalyses(functionAnalysis);
  builder.registerLoopAnalyses(loopAnalysis);
  builder.crossRegisterProxies(loopAnalysis, functionAnalysis, cgsccAnalysis,
                               moduleAnalysis);
  llvm::FunctionPassManager passes;
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::BDCEPass());
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::SimplifyCFGPass());
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      passes.run(function, functionAnalysis);
    }
  }
  return true;
}

struct RegisterInterfaceMetadataSlot {
  unsigned Index = 0;
  unsigned Kind = 0;
  std::string Unit;
  unsigned OffsetBits = 0;
  unsigned SizeBits = 0;
};

llvm::MDNode *makeRegisterInterfaceMetadataNode(
    llvm::LLVMContext &context,
    llvm::ArrayRef<RegisterInterfaceMetadataSlot> slots) {
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::SmallVector<llvm::Metadata *, 8> entries;
  for (const RegisterInterfaceMetadataSlot &slot : slots) {
    llvm::Metadata *fields[] = {
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i32, slot.Index)),
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i32, slot.Kind)),
        llvm::MDString::get(context, slot.Unit),
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i32, slot.OffsetBits)),
        llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i32, slot.SizeBits)),
    };
    entries.push_back(llvm::MDNode::get(context, fields));
  }
  return llvm::MDNode::get(context, entries);
}

bool readRegisterInterfaceMetadata(
    llvm::Function &function, llvm::StringRef name,
    std::vector<RegisterInterfaceMetadataSlot> &out) {
  out.clear();
  llvm::MDNode *node = function.getMetadata(name);
  if (node == nullptr) {
    return false;
  }
  for (llvm::Metadata *operand : node->operands()) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(operand);
    if (entry == nullptr || entry->getNumOperands() < 5) {
      return false;
    }
    auto *index =
        llvm::mdconst::dyn_extract<llvm::ConstantInt>(entry->getOperand(0));
    auto *kind =
        llvm::mdconst::dyn_extract<llvm::ConstantInt>(entry->getOperand(1));
    auto *unit =
        llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(2));
    auto *offset =
        llvm::mdconst::dyn_extract<llvm::ConstantInt>(entry->getOperand(3));
    auto *size =
        llvm::mdconst::dyn_extract<llvm::ConstantInt>(entry->getOperand(4));
    if (index == nullptr || kind == nullptr || unit == nullptr ||
        offset == nullptr || size == nullptr) {
      return false;
    }
    RegisterInterfaceMetadataSlot slot;
    slot.Index = static_cast<unsigned>(index->getZExtValue());
    slot.Kind = static_cast<unsigned>(kind->getZExtValue());
    slot.Unit = unit->getString().str();
    slot.OffsetBits = static_cast<unsigned>(offset->getZExtValue());
    slot.SizeBits = static_cast<unsigned>(size->getZExtValue());
    out.push_back(std::move(slot));
  }
  return true;
}

bool sameRegisterInterfaceMetadataSlots(
    llvm::ArrayRef<RegisterInterfaceMetadataSlot> actual,
    llvm::ArrayRef<RegisterInterfaceMetadataSlot> expected) {
  if (actual.size() != expected.size()) {
    return false;
  }
  for (unsigned index = 0; index < actual.size(); ++index) {
    if (actual[index].Index != expected[index].Index ||
        actual[index].Kind != expected[index].Kind ||
        actual[index].Unit != expected[index].Unit ||
        actual[index].OffsetBits != expected[index].OffsetBits ||
        actual[index].SizeBits != expected[index].SizeBits) {
      return false;
    }
  }
  return true;
}

// 返回 {i64, i64} 的字段 1 由 partial_read(@R9) + 形参 1 计算；caller 只看
// 字段 0 → 字段 1 被裁，形参 1 与 @R9 的读在不动点后续轮被级联清除。
bool testDeadInterfaceEliminationPrunesDeadReturnFieldAndCascadingPartialReadAndParam() {
  llvm::LLVMContext context;
  llvm::Module module("die-prune-field", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_field_sink");
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i64Type, 64, 64);
  partialRead->setMemoryEffects(
      llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
  partialRead->addFnAttr(llvm::Attribute::NoUnwind);
  partialRead->addFnAttr(llvm::Attribute::WillReturn);
  const std::string partialReadName = partialRead->getName().str();

  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_field_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *fieldOne = calleeBuilder.CreateAdd(
      calleeBuilder.CreateCall(
          partialRead, {r9, llvm::ConstantInt::get(i64Type, 0)}, "r9.read"),
      callee->getArg(1), "field1");
  llvm::Value *result = llvm::PoisonValue::get(structType);
  result = calleeBuilder.CreateInsertValue(result, callee->getArg(0), {0});
  result = calleeBuilder.CreateInsertValue(result, fieldOne, {1});
  calleeBuilder.CreateRet(result);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_field_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *call = callerBuilder.CreateCall(
      callee, {llvm::ConstantInt::get(i64Type, 5),
               llvm::ConstantInt::get(i64Type, 7)},
      "callee.ret");
  callerBuilder.CreateStore(
      callerBuilder.CreateExtractValue(call, {0}, "field0"), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 1,
                   "dead return field was not counted");
  ok &= expect(summary.DeadParamsRemoved == 1,
               "cascading dead parameter was not counted");
  callee = module.getFunction("die_field_callee");
  caller = module.getFunction("die_field_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "rewritten field functions are missing");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isIntegerTy(64),
                 "dead return field did not shrink struct return to i64");
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getType()->isIntegerTy(64),
                 "dead parameter did not cascade away");
    ok &= expect(!functionHasRegisterRead(*callee, r9),
                 "dead @R9 partial_read survived interface pruning");
    ok &= expect(countCallsToName(*callee, partialReadName) == 0,
                 "dead partial_read call survived interface pruning");
  }
  if (caller != nullptr) {
    llvm::CallBase *newCall =
        findCallTo(*caller, "die_field_callee");
    ok &= expect(newCall != nullptr && newCall->arg_size() == 1 &&
                     newCall->getType()->isIntegerTy(64),
                 "caller call was not updated to the pruned interface");
  }
  return ok &&
         verifyOk(module, "module failed verifier after dead field test");
}

// {i64, i32, i64} 只用字段 0/2 → {i64, i64} 且旧索引 2 重映射到 1；
// 全死多字段 struct 返回 → void 并清掉 returns metadata；
// 调用点结果未用的单标量 i32/i64 返回必须保留原标量类型。
bool testDeadInterfaceEliminationRemapsStructAndPreservesUnusedScalarReturn() {
  llvm::LLVMContext context;
  llvm::Module module("die-remap-struct", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_remap_sink");

  auto *structType =
      llvm::StructType::get(context, {i64Type, i32Type, i64Type});
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_remap_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *result = llvm::PoisonValue::get(structType);
  result = calleeBuilder.CreateInsertValue(result, callee->getArg(0), {0});
  result = calleeBuilder.CreateInsertValue(
      result, llvm::ConstantInt::get(i32Type, 7), {1});
  result = calleeBuilder.CreateInsertValue(
      result,
      calleeBuilder.CreateAdd(callee->getArg(0),
                              llvm::ConstantInt::get(i64Type, 1)),
      {2});
  calleeBuilder.CreateRet(result);

  llvm::Function *callee2 = llvm::Function::Create(
      llvm::FunctionType::get(i64Type, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_scalar_callee", module);
  llvm::BasicBlock *callee2Entry =
      llvm::BasicBlock::Create(context, "entry", callee2);
  llvm::IRBuilder<> callee2Builder(callee2Entry);
  llvm::Value *sum =
      callee2Builder.CreateAdd(callee2->getArg(0), callee2->getArg(1));
  auto *sideEffectSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_scalar_side_effect");
  callee2Builder.CreateStore(sum, sideEffectSink);
  callee2Builder.CreateRet(sum);

  llvm::Function *callee3 = llvm::Function::Create(
      llvm::FunctionType::get(i32Type, {}, false),
      llvm::GlobalValue::InternalLinkage, "die_scalar_i32_callee", module);
  llvm::BasicBlock *callee3Entry =
      llvm::BasicBlock::Create(context, "entry", callee3);
  llvm::IRBuilder<> callee3Builder(callee3Entry);
  callee3Builder.CreateRet(llvm::ConstantInt::get(i32Type, 7));

  auto *allDeadStructType =
      llvm::StructType::get(context, {i64Type, i32Type});
  llvm::Function *calleeAllDead = llvm::Function::Create(
      llvm::FunctionType::get(allDeadStructType, {}, false),
      llvm::GlobalValue::InternalLinkage, "die_all_dead_struct_callee", module);
  llvm::BasicBlock *calleeAllDeadEntry =
      llvm::BasicBlock::Create(context, "entry", calleeAllDead);
  llvm::IRBuilder<> calleeAllDeadBuilder(calleeAllDeadEntry);
  llvm::Value *allDeadResult = llvm::PoisonValue::get(allDeadStructType);
  allDeadResult = calleeAllDeadBuilder.CreateInsertValue(
      allDeadResult, llvm::ConstantInt::get(i64Type, 11), {0});
  allDeadResult = calleeAllDeadBuilder.CreateInsertValue(
      allDeadResult, llvm::ConstantInt::get(i32Type, 22), {1});
  calleeAllDeadBuilder.CreateRet(allDeadResult);
  calleeAllDead->setMetadata("notdec.register.returns",
                             llvm::MDNode::get(context, {}));

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_remap_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::Value *aggregate =
      callerBuilder.CreateCall(callee, {llvm::ConstantInt::get(i64Type, 9)},
                               "aggregate");
  llvm::Value *field0 =
      callerBuilder.CreateExtractValue(aggregate, {0}, "field0");
  llvm::Value *field2 =
      callerBuilder.CreateExtractValue(aggregate, {2}, "field2");
  callerBuilder.CreateStore(
      callerBuilder.CreateAdd(field0, field2), sink);
  callerBuilder.CreateCall(callee2, {llvm::ConstantInt::get(i64Type, 3),
                                     llvm::ConstantInt::get(i64Type, 4)});
  callerBuilder.CreateCall(callee3);
  callerBuilder.CreateCall(calleeAllDead);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 3,
                   "struct return field removal was not counted");
  ok &= expect(summary.DeadScalarReturnsRemoved == 0,
               "scalar return removal must stay zero");
  callee = module.getFunction("die_remap_callee");
  callee2 = module.getFunction("die_scalar_callee");
  callee3 = module.getFunction("die_scalar_i32_callee");
  calleeAllDead = module.getFunction("die_all_dead_struct_callee");
  caller = module.getFunction("die_remap_caller");
  ok &= expect(callee != nullptr && callee2 != nullptr &&
                   callee3 != nullptr && calleeAllDead != nullptr &&
                   caller != nullptr,
               "remapped functions are missing");
  if (callee != nullptr) {
    auto *newStruct = llvm::dyn_cast<llvm::StructType>(callee->getReturnType());
    ok &= expect(newStruct != nullptr && newStruct->getNumElements() == 2 &&
                     newStruct->getElementType(0)->isIntegerTy(64) &&
                     newStruct->getElementType(1)->isIntegerTy(64),
                 "struct return was not remapped to {i64, i64}");
  }
  if (callee2 != nullptr) {
    ok &= expect(callee2->getReturnType()->isIntegerTy(64),
                 "unused i64 scalar return must be preserved");
    ok &= expect(callee2->arg_size() == 2,
                 "live scalar callee parameters were dropped");
  }
  if (callee3 != nullptr) {
    ok &= expect(callee3->getReturnType()->isIntegerTy(32),
                 "unused i32 scalar return must be preserved");
  }
  if (calleeAllDead != nullptr) {
    ok &= expect(calleeAllDead->getReturnType()->isVoidTy(),
                 "fully dead struct return was not dropped to void");
    ok &= expect(calleeAllDead->getMetadata("notdec.register.returns") ==
                     nullptr,
                 "stale returns metadata survived void return pruning");
  }
  if (caller != nullptr) {
    bool sawIndexZero = false;
    bool sawIndexOne = false;
    bool sawOldIndexTwo = false;
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(&inst);
      if (extract == nullptr || extract->getNumIndices() != 1) {
        continue;
      }
      unsigned index = extract->getIndices()[0];
      if (index == 0) {
        sawIndexZero = true;
      } else if (index == 1) {
        sawIndexOne = true;
      } else if (index == 2) {
        sawOldIndexTwo = true;
      }
    }
    ok &= expect(sawIndexZero && sawIndexOne && !sawOldIndexTwo,
                 "struct return extract indices were not remapped");
    llvm::CallBase *scalarCall = findCallTo(*caller, "die_scalar_callee");
    ok &= expect(scalarCall != nullptr &&
                     scalarCall->getType()->isIntegerTy(64),
                 "caller call to i64 scalar callee lost its result type");
    llvm::CallBase *i32Call = findCallTo(*caller, "die_scalar_i32_callee");
    ok &= expect(i32Call != nullptr &&
                     i32Call->getType()->isIntegerTy(32),
                 "caller call to i32 scalar callee lost its result type");
    llvm::CallBase *allDeadCall =
        findCallTo(*caller, "die_all_dead_struct_callee");
    ok &= expect(allDeadCall != nullptr && allDeadCall->getType()->isVoidTy(),
                 "caller call to fully dead struct callee was not updated");
  }
  return ok &&
         verifyOk(module, "module failed verifier after remap struct test");
}

// 3 字段 struct 返回裁为 2 字段、3 形参裁为 2 形参：保留槽按原顺序重排为
// 0, 1，寄存器名、kind 与位段必须与存活旧槽完全一致。
bool testDeadInterfaceEliminationRemapsRegisterInterfaceMetadata() {
  llvm::LLVMContext context;
  llvm::Module module("die-metadata-remap", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_metadata_sink");

  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type, i64Type});
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(structType,
                              {i64Type, i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_metadata_callee", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *result = llvm::PoisonValue::get(structType);
  result = calleeBuilder.CreateInsertValue(result, callee->getArg(0), {0});
  result = calleeBuilder.CreateInsertValue(
      result, llvm::ConstantInt::get(i64Type, 11), {1});
  result = calleeBuilder.CreateInsertValue(result, callee->getArg(2), {2});
  calleeBuilder.CreateRet(result);
  callee->setMetadata(
      "notdec.register.params",
      makeRegisterInterfaceMetadataNode(
          context,
          {{0, 0, "RDI", 0, 64},
           {1, 0, "RSI", 0, 32},
           {2, 1, "XMM0_Qa", 0, 128}}));
  callee->setMetadata(
      "notdec.register.returns",
      makeRegisterInterfaceMetadataNode(
          context,
          {{0, 0, "RAX", 0, 64},
           {1, 0, "RDX", 0, 32},
           {2, 0, "RCX", 0, 64}}));

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_metadata_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::Value *aggregate = callerBuilder.CreateCall(
      callee,
      {llvm::ConstantInt::get(i64Type, 1),
       llvm::ConstantInt::get(i64Type, 2),
       llvm::ConstantInt::get(i64Type, 3)},
      "aggregate");
  llvm::Value *field0 =
      callerBuilder.CreateExtractValue(aggregate, {0}, "field0");
  llvm::Value *field2 =
      callerBuilder.CreateExtractValue(aggregate, {2}, "field2");
  callerBuilder.CreateStore(callerBuilder.CreateAdd(field0, field2), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 1,
                   "dead metadata return field was not removed");
  ok &= expect(summary.DeadParamsRemoved == 1,
               "dead metadata parameter was not removed");
  callee = module.getFunction("die_metadata_callee");
  ok &= expect(callee != nullptr, "metadata callee is missing");
  if (callee != nullptr) {
    auto *newStruct =
        llvm::dyn_cast<llvm::StructType>(callee->getReturnType());
    ok &= expect(newStruct != nullptr && newStruct->getNumElements() == 2,
                 "metadata callee return struct was not pruned to 2 fields");
    ok &= expect(callee->arg_size() == 2,
                 "metadata callee parameters were not pruned to 2");
    std::vector<RegisterInterfaceMetadataSlot> returnSlots;
    ok &= expect(
        readRegisterInterfaceMetadata(*callee, "notdec.register.returns",
                                      returnSlots),
        "returns metadata disappeared after pruning");
    ok &= expect(
        sameRegisterInterfaceMetadataSlots(
            returnSlots,
            {{0, 0, "RAX", 0, 64}, {1, 0, "RCX", 0, 64}}),
        "returns metadata slots were not filtered and reindexed");
    std::vector<RegisterInterfaceMetadataSlot> paramSlots;
    ok &= expect(
        readRegisterInterfaceMetadata(*callee, "notdec.register.params",
                                      paramSlots),
        "params metadata disappeared after pruning");
    ok &= expect(
        sameRegisterInterfaceMetadataSlots(
            paramSlots,
            {{0, 0, "RDI", 0, 64}, {1, 1, "XMM0_Qa", 0, 128}}),
        "params metadata slots were not filtered and reindexed");
  }
  return ok && verifyOk(module,
                        "module failed verifier after metadata remap test");
}

// 2 字段 struct 返回裁为单标量、全部形参被裁：returns metadata 只剩旧索引 0
// 对应的单项且重排为 0，params metadata 清空为 nullptr。
bool testDeadInterfaceEliminationDropsRegisterMetadataForAllDeadParams() {
  llvm::LLVMContext context;
  llvm::Module module("die-metadata-scalar", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_metadata_scalar_sink");

  auto *structType = llvm::StructType::get(context, {i64Type, i64Type});
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_metadata_scalar_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *result = llvm::PoisonValue::get(structType);
  result = calleeBuilder.CreateInsertValue(
      result, llvm::ConstantInt::get(i64Type, 5), {0});
  result = calleeBuilder.CreateInsertValue(
      result, llvm::ConstantInt::get(i64Type, 6), {1});
  calleeBuilder.CreateRet(result);
  callee->setMetadata(
      "notdec.register.params",
      makeRegisterInterfaceMetadataNode(
          context, {{0, 0, "RDI", 0, 64}, {1, 0, "RSI", 0, 64}}));
  callee->setMetadata(
      "notdec.register.returns",
      makeRegisterInterfaceMetadataNode(
          context, {{0, 0, "RAX", 0, 64}, {1, 0, "RDX", 0, 64}}));

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_metadata_scalar_caller",
      module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::Value *aggregate = callerBuilder.CreateCall(
      callee,
      {llvm::ConstantInt::get(i64Type, 1),
       llvm::ConstantInt::get(i64Type, 2)},
      "aggregate");
  callerBuilder.CreateStore(
      callerBuilder.CreateExtractValue(aggregate, {0}, "field0"), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 1,
                   "dead scalar-return struct field was not removed");
  ok &= expect(summary.DeadParamsRemoved == 2,
               "all-dead metadata parameters were not removed");
  callee = module.getFunction("die_metadata_scalar_callee");
  ok &= expect(callee != nullptr, "metadata scalar callee is missing");
  if (callee != nullptr) {
    ok &= expect(callee->getReturnType()->isIntegerTy(64),
                 "metadata scalar callee did not return i64");
    ok &= expect(callee->arg_size() == 0,
                 "metadata scalar callee kept dead parameters");
    std::vector<RegisterInterfaceMetadataSlot> returnSlots;
    ok &= expect(
        readRegisterInterfaceMetadata(*callee, "notdec.register.returns",
                                      returnSlots),
        "returns metadata disappeared for pruned scalar return");
    ok &= expect(
        sameRegisterInterfaceMetadataSlots(
            returnSlots, {{0, 0, "RAX", 0, 64}}),
        "returns metadata was not reduced to the single live slot");
    ok &= expect(callee->getMetadata("notdec.register.params") == nullptr,
                 "all-dead params metadata was not cleared to nullptr");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after scalar metadata test");
}

// 自递归内部函数的死返回字段与死形参：外层 call 与自调用都必须同步重写。
bool testDeadInterfaceEliminationHandlesSelfRecursion() {
  llvm::LLVMContext context;
  llvm::Module module("die-self-recursion", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_rec_sink");
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});

  llvm::Function *recursive = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_recursive", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", recursive);
  llvm::BasicBlock *base =
      llvm::BasicBlock::Create(context, "base", recursive);
  llvm::BasicBlock *recBlock =
      llvm::BasicBlock::Create(context, "rec", recursive);
  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(
      entryBuilder.CreateICmpEQ(recursive->getArg(0),
                                llvm::ConstantInt::get(i64Type, 0)),
      base, recBlock);
  llvm::IRBuilder<> baseBuilder(base);
  llvm::Value *baseValue = llvm::PoisonValue::get(structType);
  baseValue = baseBuilder.CreateInsertValue(
      baseValue, recursive->getArg(0), {0});
  baseValue = baseBuilder.CreateInsertValue(
      baseValue, recursive->getArg(0), {1});
  baseBuilder.CreateRet(baseValue);
  llvm::IRBuilder<> recBuilder(recBlock);
  llvm::Value *next = recBuilder.CreateSub(
      recursive->getArg(0), llvm::ConstantInt::get(i64Type, 1));
  llvm::CallInst *selfCall = recBuilder.CreateCall(
      recursive, {next, llvm::ConstantInt::get(i64Type, 0)}, "self");
  llvm::Value *carried =
      recBuilder.CreateExtractValue(selfCall, {0}, "carried");
  llvm::Value *recValue = llvm::PoisonValue::get(structType);
  recValue = recBuilder.CreateInsertValue(recValue, carried, {0});
  recValue = recBuilder.CreateInsertValue(
      recValue, recursive->getArg(0), {1});
  recBuilder.CreateRet(recValue);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_rec_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *outer = callerBuilder.CreateCall(
      recursive, {llvm::ConstantInt::get(i64Type, 4),
                  llvm::ConstantInt::get(i64Type, 99)},
      "outer");
  callerBuilder.CreateStore(
      callerBuilder.CreateExtractValue(outer, {0}, "outer.field0"), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 1,
                   "recursive dead return field was not counted");
  ok &= expect(summary.DeadParamsRemoved == 1,
               "recursive dead parameter was not counted");
  recursive = module.getFunction("die_recursive");
  caller = module.getFunction("die_rec_caller");
  ok &= expect(recursive != nullptr && caller != nullptr,
               "rewritten recursive function is missing");
  if (recursive != nullptr) {
    ok &= expect(recursive->getReturnType()->isIntegerTy(64),
                 "recursive struct return did not shrink to i64");
    ok &= expect(recursive->arg_size() == 1,
                 "recursive dead parameter was not dropped");
    llvm::CallBase *selfCall = findCallTo(*recursive, "die_recursive");
    ok &= expect(selfCall != nullptr && selfCall->arg_size() == 1 &&
                     selfCall->getType()->isIntegerTy(64),
                 "self-recursive call was not rewritten");
  }
  if (caller != nullptr) {
    llvm::CallBase *outer = findCallTo(*caller, "die_recursive");
    ok &= expect(outer != nullptr && outer->arg_size() == 1 &&
                     outer->getType()->isIntegerTy(64),
                 "outer call to recursive function was not rewritten");
  }
  return ok &&
         verifyOk(module, "module failed verifier after self recursion test");
}

// 外部链接 / 无调用者根函数 / 取地址 / Pinned / Sound=true 必须原样不动。
bool testDeadInterfaceEliminationGuardsExternalRootAddrTakenPinnedAndSound() {
  llvm::LLVMContext context;
  llvm::Module module("die-guards", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_guard_sink");
  auto *addressSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_guard_addr_slot");

  auto makeCallee = [&](llvm::StringRef name,
                        llvm::GlobalValue::LinkageTypes linkage) {
    llvm::Function *function = llvm::Function::Create(
        llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
        linkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *result = llvm::PoisonValue::get(structType);
    result = builder.CreateInsertValue(result, function->getArg(0), {0});
    result = builder.CreateInsertValue(result, function->getArg(1), {1});
    builder.CreateRet(result);
    return function;
  };

  llvm::Function *externalCallee =
      makeCallee("die_guard_external", llvm::GlobalValue::ExternalLinkage);
  llvm::Function *rootCallee =
      makeCallee("die_guard_root", llvm::GlobalValue::InternalLinkage);
  (void)rootCallee;
  llvm::Function *addressTakenCallee =
      makeCallee("die_guard_addr", llvm::GlobalValue::InternalLinkage);
  llvm::Function *pinnedCallee =
      makeCallee("die_guard_pinned", llvm::GlobalValue::InternalLinkage);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_guard_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(addressTakenCallee, addressSlot);
  auto callAndConsume = [&](llvm::Function *callee) {
    llvm::CallInst *call = builder.CreateCall(
        callee, {llvm::ConstantInt::get(i64Type, 1),
                 llvm::ConstantInt::get(i64Type, 2)},
        "guard.call");
    builder.CreateStore(builder.CreateExtractValue(call, {0}), sink);
  };
  callAndConsume(externalCallee);
  callAndConsume(addressTakenCallee);
  callAndConsume(pinnedCallee);
  builder.CreateRetVoid();

  std::set<std::string> pinnedNames{"die_guard_pinned"};
  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  options.PinnedFunctionNames = &pinnedNames;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.FunctionsRewritten == 0 &&
                       summary.DeadReturnFieldsRemoved == 0 &&
                       summary.DeadScalarReturnsRemoved == 0 &&
                       summary.DeadParamsRemoved == 0,
                   "guarded functions were rewritten");
  for (llvm::StringRef name :
       {"die_guard_external", "die_guard_root", "die_guard_addr",
        "die_guard_pinned"}) {
    llvm::Function *function = module.getFunction(name);
    ok &= expect(function != nullptr &&
                     function->getReturnType() == structType &&
                     function->arg_size() == 2,
                 "guarded function signature changed");
  }
  ok &= verifyOk(module, "module failed verifier after guard test");

  // Sound=true：即便候选函数完全可裁，也必须立即返回空 summary 且不改 IR。
  llvm::LLVMContext soundContext;
  llvm::Module soundModule("die-sound", soundContext);
  soundModule.setDataLayout("e-p:64:64");
  auto *soundI64Type = llvm::Type::getInt64Ty(soundContext);
  auto *soundStruct =
      llvm::StructType::get(soundContext, {soundI64Type, soundI64Type});
  llvm::Function *soundCallee = llvm::Function::Create(
      llvm::FunctionType::get(soundStruct,
                              {soundI64Type, soundI64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_sound_callee", soundModule);
  llvm::BasicBlock *soundEntry =
      llvm::BasicBlock::Create(soundContext, "entry", soundCallee);
  llvm::IRBuilder<> soundBuilder(soundEntry);
  llvm::Value *soundResult = llvm::PoisonValue::get(soundStruct);
  soundResult =
      soundBuilder.CreateInsertValue(soundResult, soundCallee->getArg(0), {0});
  soundResult =
      soundBuilder.CreateInsertValue(soundResult, soundCallee->getArg(1), {1});
  soundBuilder.CreateRet(soundResult);
  llvm::Function *soundCaller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(soundContext), {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_sound_caller", soundModule);
  llvm::BasicBlock *soundCallerEntry =
      llvm::BasicBlock::Create(soundContext, "entry", soundCaller);
  llvm::IRBuilder<> soundCallerBuilder(soundCallerEntry);
  llvm::CallInst *soundCall = soundCallerBuilder.CreateCall(
      soundCallee, {llvm::ConstantInt::get(soundI64Type, 1),
                    llvm::ConstantInt::get(soundI64Type, 2)});
  soundCallerBuilder.CreateStore(
      soundCallerBuilder.CreateExtractValue(soundCall, {0}),
      new llvm::GlobalVariable(
          soundModule, soundI64Type, false,
          llvm::GlobalValue::ExternalLinkage, nullptr, "die_sound_sink"));
  soundCallerBuilder.CreateRetVoid();
  notdec::bin2llvm::DeadInterfaceEliminationOptions soundOptions;
  soundOptions.Sound = true;
  notdec::bin2llvm::DeadInterfaceEliminationSummary soundSummary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          soundModule, soundOptions, runDeadInterfaceSimplify);
  ok &= expect(soundSummary.Rounds == 0 &&
                   soundSummary.FunctionsRewritten == 0 &&
                   soundSummary.DeadReturnFieldsRemoved == 0 &&
                   soundSummary.DeadScalarReturnsRemoved == 0 &&
                   soundSummary.DeadParamsRemoved == 0,
               "Sound=true did not return an empty summary");
  soundCallee = soundModule.getFunction("die_sound_callee");
  ok &= expect(soundCallee != nullptr &&
                   soundCallee->getReturnType() == soundStruct &&
                   soundCallee->arg_size() == 2,
               "Sound=true modified the module");
  ok &= verifyOk(soundModule, "module failed verifier after sound guard test");
  return ok;
}

// struct 返回值直接传给外部调用（非 ExtractValue 用户）不裁；形参 store 回
// @RDI 全局寄存器也不裁。
bool testDeadInterfaceEliminationGuardsEscapingStructReturnAndStoredParam() {
  llvm::LLVMContext context;
  llvm::Module module("die-escape-guards", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_escape_sink");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");

  llvm::Function *structCallee = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_escape_struct", module);
  llvm::BasicBlock *structEntry =
      llvm::BasicBlock::Create(context, "entry", structCallee);
  llvm::IRBuilder<> structBuilder(structEntry);
  llvm::Value *structResult = llvm::PoisonValue::get(structType);
  structResult = structBuilder.CreateInsertValue(
      structResult,
      structBuilder.CreateAdd(structCallee->getArg(0),
                              llvm::ConstantInt::get(i64Type, 1)),
      {0});
  structResult = structBuilder.CreateInsertValue(
      structResult, structCallee->getArg(1), {1});
  structBuilder.CreateRet(structResult);

  llvm::Function *externalConsumer = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {structType}, false),
      llvm::GlobalValue::ExternalLinkage, "die_escape_consumer", module);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_escape_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *structCall = callerBuilder.CreateCall(
      structCallee, {llvm::ConstantInt::get(i64Type, 4),
                     llvm::ConstantInt::get(i64Type, 8)});
  callerBuilder.CreateCall(externalConsumer, {structCall});
  callerBuilder.CreateRetVoid();

  llvm::Function *storedParamCallee = llvm::Function::Create(
      llvm::FunctionType::get(i64Type, {i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_stored_param", module);
  llvm::BasicBlock *storedEntry =
      llvm::BasicBlock::Create(context, "entry", storedParamCallee);
  llvm::IRBuilder<> storedBuilder(storedEntry);
  storeRegister(storedBuilder, rdi, storedParamCallee->getArg(0), "RDI");
  storedBuilder.CreateRet(llvm::ConstantInt::get(i64Type, 11));

  llvm::Function *storedCaller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_stored_caller", module);
  llvm::BasicBlock *storedCallerEntry =
      llvm::BasicBlock::Create(context, "entry", storedCaller);
  llvm::IRBuilder<> storedCallerBuilder(storedCallerEntry);
  llvm::Value *storedReturn = storedCallerBuilder.CreateCall(
      storedParamCallee, {llvm::ConstantInt::get(i64Type, 42)});
  storedCallerBuilder.CreateStore(storedReturn, sink);
  storedCallerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.FunctionsRewritten == 0,
                   "escaping struct or stored parameter function was rewritten");
  structCallee = module.getFunction("die_escape_struct");
  storedParamCallee = module.getFunction("die_stored_param");
  ok &= expect(structCallee != nullptr &&
                   structCallee->getReturnType() == structType &&
                   structCallee->arg_size() == 2,
               "struct return escaping to external call was pruned");
  ok &= expect(storedParamCallee != nullptr &&
                   storedParamCallee->arg_size() == 1 &&
                   hasRegisterStore(*storedParamCallee, "RDI"),
               "parameter stored back to @RDI was pruned");
  return ok && verifyOk(module,
                        "module failed verifier after escape guard test");
}

bool valueContainsPoisonConstant(const llvm::Value *value) {
  if (llvm::isa<llvm::PoisonValue>(value)) {
    return true;
  }
  if (const auto *constant = llvm::dyn_cast<llvm::Constant>(value)) {
    for (const llvm::Use &operand : constant->operands()) {
      if (valueContainsPoisonConstant(operand.get())) {
        return true;
      }
    }
  }
  return false;
}

bool moduleContainsPoisonOperand(llvm::Module &module) {
  for (llvm::Function &function : module) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      for (const llvm::Use &operand : inst.operands()) {
        if (valueContainsPoisonConstant(operand.get())) {
          return true;
        }
      }
    }
  }
  return false;
}

// 自递归内部函数：rec 路径把递归调用返回的字段 1 经 PHI 塞回自己的返回
// 字段 1，形成闭合自环；外部调用点只看字段 0 → 字段 1 必须在全局定点里判死
// 删除，并把返回类型裁成 i64。
bool testDeadInterfaceEliminationPrunesSelfRecursiveDeadReturnFieldThroughPhi() {
  llvm::LLVMContext context;
  llvm::Module module("die-self-recursive-phi", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_self_phi_sink");

  llvm::Function *recursive = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_self_phi_recursive", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", recursive);
  llvm::BasicBlock *base =
      llvm::BasicBlock::Create(context, "base", recursive);
  llvm::BasicBlock *rec =
      llvm::BasicBlock::Create(context, "rec", recursive);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", recursive);
  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(
      entryBuilder.CreateICmpEQ(recursive->getArg(0),
                                llvm::ConstantInt::get(i64Type, 0)),
      base, rec);
  llvm::IRBuilder<> baseBuilder(base);
  baseBuilder.CreateBr(merge);
  llvm::IRBuilder<> recBuilder(rec);
  llvm::Value *next = recBuilder.CreateSub(
      recursive->getArg(0), llvm::ConstantInt::get(i64Type, 1));
  llvm::CallInst *selfCall = recBuilder.CreateCall(
      recursive, {next, recursive->getArg(1)}, "self.call");
  llvm::Value *selfField0 =
      recBuilder.CreateExtractValue(selfCall, {0}, "self.field0");
  llvm::Value *selfField1 =
      recBuilder.CreateExtractValue(selfCall, {1}, "self.field1");
  recBuilder.CreateBr(merge);
  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *m0 = mergeBuilder.CreatePHI(i64Type, 2, "ret.RAX");
  m0->addIncoming(recursive->getArg(1), base);
  m0->addIncoming(selfField0, rec);
  llvm::PHINode *m1 = mergeBuilder.CreatePHI(i64Type, 2, "ret.R10");
  m1->addIncoming(recursive->getArg(0), base);
  m1->addIncoming(selfField1, rec);
  llvm::Value *result = llvm::PoisonValue::get(structType);
  result = mergeBuilder.CreateInsertValue(result, m0, {0});
  result = mergeBuilder.CreateInsertValue(result, m1, {1});
  mergeBuilder.CreateRet(result);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_self_phi_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *outer = callerBuilder.CreateCall(
      recursive,
      {llvm::ConstantInt::get(i64Type, 4),
       llvm::ConstantInt::get(i64Type, 99)},
      "outer");
  callerBuilder.CreateStore(
      callerBuilder.CreateExtractValue(outer, {0}, "outer.field0"), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(module, options, nullptr);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 1,
                   "self-recursive dead return field was not counted");
  recursive = module.getFunction("die_self_phi_recursive");
  caller = module.getFunction("die_self_phi_caller");
  ok &= expect(recursive != nullptr && caller != nullptr,
               "rewritten self-recursive functions are missing");
  if (recursive != nullptr) {
    ok &= expect(recursive->getReturnType()->isIntegerTy(64),
                 "self-recursive struct return did not shrink to i64");
    ok &= expect(recursive->arg_size() == 2,
                 "self-recursive live parameters were dropped");
    llvm::CallBase *selfCall =
        findCallTo(*recursive, "die_self_phi_recursive");
    ok &= expect(selfCall != nullptr &&
                     selfCall->getType()->isIntegerTy(64),
                 "self-recursive call was not updated to i64");
  }
  if (caller != nullptr) {
    llvm::CallBase *outer = findCallTo(*caller, "die_self_phi_recursive");
    ok &= expect(outer != nullptr && outer->getType()->isIntegerTy(64),
                 "outer call to self-recursive function was not updated");
  }
  ok &= expect(!moduleContainsPoisonOperand(module),
               "poison remained after self-recursive dead field pruning");
  return ok &&
         verifyOk(module,
                  "module failed verifier after self-recursive phi field test");
}

// 互递归内部函数：F 与 G 互相把对方返回的字段 1 塞回自己的返回字段 1，
// 闭合环没有任何外部观察种子；外部只看 F 的字段 0 → F/G 字段 1 同时判死，
// 两者返回类型都裁成 i64。
bool testDeadInterfaceEliminationPrunesMutuallyRecursiveDeadReturnField() {
  llvm::LLVMContext context;
  llvm::Module module("die-mutual-recursion", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_mutual_sink");

  llvm::Function *functionF = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_mutual_f", module);
  llvm::Function *functionG = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_mutual_g", module);
  auto buildMutualBody = [&](llvm::Function *function,
                             llvm::Function *callee, llvm::StringRef prefix) {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *base =
        llvm::BasicBlock::Create(context, "base", function);
    llvm::BasicBlock *rec =
        llvm::BasicBlock::Create(context, "rec", function);
    llvm::IRBuilder<> entryBuilder(entry);
    entryBuilder.CreateCondBr(
        entryBuilder.CreateICmpEQ(function->getArg(0),
                                  llvm::ConstantInt::get(i64Type, 0)),
        base, rec);
    llvm::IRBuilder<> baseBuilder(base);
    llvm::Value *baseResult = llvm::PoisonValue::get(structType);
    baseResult =
        baseBuilder.CreateInsertValue(baseResult, function->getArg(1), {0});
    baseResult =
        baseBuilder.CreateInsertValue(baseResult, function->getArg(0), {1});
    baseBuilder.CreateRet(baseResult);
    llvm::IRBuilder<> recBuilder(rec);
    llvm::Value *next = recBuilder.CreateSub(
        function->getArg(0), llvm::ConstantInt::get(i64Type, 1));
    llvm::CallInst *nestedCall = recBuilder.CreateCall(
        callee, {next, function->getArg(1)}, prefix + ".call");
    llvm::Value *field0 = recBuilder.CreateExtractValue(nestedCall, {0},
                                                        prefix + ".field0");
    llvm::Value *field1 = recBuilder.CreateExtractValue(nestedCall, {1},
                                                        prefix + ".field1");
    llvm::Value *recResult = llvm::PoisonValue::get(structType);
    recResult = recBuilder.CreateInsertValue(recResult, field0, {0});
    recResult = recBuilder.CreateInsertValue(recResult, field1, {1});
    recBuilder.CreateRet(recResult);
  };
  buildMutualBody(functionF, functionG, "to.g");
  buildMutualBody(functionG, functionF, "to.f");

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_mutual_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *outer = callerBuilder.CreateCall(
      functionF,
      {llvm::ConstantInt::get(i64Type, 4),
       llvm::ConstantInt::get(i64Type, 99)},
      "outer");
  callerBuilder.CreateStore(
      callerBuilder.CreateExtractValue(outer, {0}, "outer.field0"), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(module, options, nullptr);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 2,
                   "mutually recursive dead return fields were not counted");
  functionF = module.getFunction("die_mutual_f");
  functionG = module.getFunction("die_mutual_g");
  caller = module.getFunction("die_mutual_caller");
  ok &= expect(functionF != nullptr && functionG != nullptr &&
                   caller != nullptr,
               "rewritten mutually recursive functions are missing");
  if (functionF != nullptr && functionG != nullptr) {
    ok &= expect(functionF->getReturnType()->isIntegerTy(64),
                 "mutual F struct return did not shrink to i64");
    ok &= expect(functionG->getReturnType()->isIntegerTy(64),
                 "mutual G struct return did not shrink to i64");
    ok &= expect(functionF->arg_size() == 2 && functionG->arg_size() == 2,
                 "mutually recursive live parameters were dropped");
    llvm::CallBase *callToF = findCallTo(*functionG, "die_mutual_f");
    ok &= expect(callToF != nullptr &&
                     callToF->getType()->isIntegerTy(64),
                 "G's call to F was not updated to i64");
    llvm::CallBase *callToG = findCallTo(*functionF, "die_mutual_g");
    ok &= expect(callToG != nullptr &&
                     callToG->getType()->isIntegerTy(64),
                 "F's call to G was not updated to i64");
  }
  if (caller != nullptr) {
    llvm::CallBase *outer = findCallTo(*caller, "die_mutual_f");
    ok &= expect(outer != nullptr && outer->getType()->isIntegerTy(64),
                 "outer call to mutual F was not updated");
  }
  ok &= expect(!moduleContainsPoisonOperand(module),
               "poison remained after mutual dead field pruning");
  return ok &&
         verifyOk(module,
                  "module failed verifier after mutual recursion field test");
}

// 负例：递归字段 1 虽经自环回传，但外部调用点也提取并使用了字段 1 →
// 必须保留 {i64, i64}，不能裁掉任何返回字段。
bool testDeadInterfaceEliminationKeepsSelfRecursiveLiveReturnField() {
  llvm::LLVMContext context;
  llvm::Module module("die-self-recursive-live-field", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_self_live_sink");

  llvm::Function *recursive = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_self_live_recursive", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", recursive);
  llvm::BasicBlock *base =
      llvm::BasicBlock::Create(context, "base", recursive);
  llvm::BasicBlock *rec =
      llvm::BasicBlock::Create(context, "rec", recursive);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", recursive);
  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(
      entryBuilder.CreateICmpEQ(recursive->getArg(0),
                                llvm::ConstantInt::get(i64Type, 0)),
      base, rec);
  llvm::IRBuilder<> baseBuilder(base);
  baseBuilder.CreateBr(merge);
  llvm::IRBuilder<> recBuilder(rec);
  llvm::Value *next = recBuilder.CreateSub(
      recursive->getArg(0), llvm::ConstantInt::get(i64Type, 1));
  llvm::CallInst *selfCall = recBuilder.CreateCall(
      recursive, {next, recursive->getArg(1)}, "self.call");
  llvm::Value *selfField0 =
      recBuilder.CreateExtractValue(selfCall, {0}, "self.field0");
  llvm::Value *selfField1 =
      recBuilder.CreateExtractValue(selfCall, {1}, "self.field1");
  recBuilder.CreateBr(merge);
  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *m0 = mergeBuilder.CreatePHI(i64Type, 2, "ret.RAX");
  m0->addIncoming(recursive->getArg(1), base);
  m0->addIncoming(selfField0, rec);
  llvm::PHINode *m1 = mergeBuilder.CreatePHI(i64Type, 2, "ret.R10");
  m1->addIncoming(recursive->getArg(0), base);
  m1->addIncoming(selfField1, rec);
  llvm::Value *result = llvm::PoisonValue::get(structType);
  result = mergeBuilder.CreateInsertValue(result, m0, {0});
  result = mergeBuilder.CreateInsertValue(result, m1, {1});
  mergeBuilder.CreateRet(result);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_self_live_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *outer = callerBuilder.CreateCall(
      recursive,
      {llvm::ConstantInt::get(i64Type, 4),
       llvm::ConstantInt::get(i64Type, 99)},
      "outer");
  llvm::Value *outerField0 =
      callerBuilder.CreateExtractValue(outer, {0}, "outer.field0");
  llvm::Value *outerField1 =
      callerBuilder.CreateExtractValue(outer, {1}, "outer.field1");
  callerBuilder.CreateStore(
      callerBuilder.CreateAdd(outerField0, outerField1), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 0,
                   "externally observed self-recursive field was removed");
  recursive = module.getFunction("die_self_live_recursive");
  ok &= expect(recursive != nullptr, "self-live recursive function missing");
  if (recursive != nullptr) {
    ok &= expect(recursive->getReturnType() == structType,
                 "self-recursive live struct return changed type");
    ok &= expect(recursive->arg_size() == 2,
                 "self-recursive live parameters changed");
  }
  return ok && verifyOk(module,
                        "module failed verifier after self live field test");
}

// 负例：外部只看字段 0，但函数内部把递归返回的字段 1 用作 icmp 分支条件
// （真实观察）→ 字段 1 必须保留。
bool testDeadInterfaceEliminationKeepsSelfRecursiveFieldUsedInICmpCondition() {
  llvm::LLVMContext context;
  llvm::Module module("die-self-recursive-icmp", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_self_icmp_sink");

  llvm::Function *recursive = llvm::Function::Create(
      llvm::FunctionType::get(structType, {i64Type, i64Type}, false),
      llvm::GlobalValue::InternalLinkage, "die_self_icmp_recursive", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", recursive);
  llvm::BasicBlock *base =
      llvm::BasicBlock::Create(context, "base", recursive);
  llvm::BasicBlock *rec =
      llvm::BasicBlock::Create(context, "rec", recursive);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", recursive);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", recursive);
  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(
      entryBuilder.CreateICmpEQ(recursive->getArg(0),
                                llvm::ConstantInt::get(i64Type, 0)),
      base, rec);
  llvm::IRBuilder<> baseBuilder(base);
  llvm::Value *baseResult = llvm::PoisonValue::get(structType);
  baseResult =
      baseBuilder.CreateInsertValue(baseResult, recursive->getArg(1), {0});
  baseResult =
      baseBuilder.CreateInsertValue(baseResult, recursive->getArg(0), {1});
  baseBuilder.CreateRet(baseResult);
  llvm::IRBuilder<> recBuilder(rec);
  llvm::Value *next = recBuilder.CreateSub(
      recursive->getArg(0), llvm::ConstantInt::get(i64Type, 1));
  llvm::CallInst *selfCall = recBuilder.CreateCall(
      recursive, {next, recursive->getArg(1)}, "self.call");
  llvm::Value *selfField0 =
      recBuilder.CreateExtractValue(selfCall, {0}, "self.field0");
  llvm::Value *selfField1 =
      recBuilder.CreateExtractValue(selfCall, {1}, "self.field1");
  llvm::Value *condition = recBuilder.CreateICmpEQ(
      selfField1, llvm::ConstantInt::get(i64Type, 0), "self.field1.zero");
  recBuilder.CreateCondBr(condition, left, right);

  llvm::IRBuilder<> leftBuilder(left);
  llvm::Value *leftResult = llvm::PoisonValue::get(structType);
  leftResult = leftBuilder.CreateInsertValue(leftResult, selfField0, {0});
  leftResult = leftBuilder.CreateInsertValue(leftResult, selfField1, {1});
  leftBuilder.CreateRet(leftResult);
  llvm::IRBuilder<> rightBuilder(right);
  llvm::Value *rightResult = llvm::PoisonValue::get(structType);
  rightResult =
      rightBuilder.CreateInsertValue(rightResult, recursive->getArg(1), {0});
  rightResult = rightBuilder.CreateInsertValue(rightResult, selfField1, {1});
  rightBuilder.CreateRet(rightResult);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_self_icmp_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *outer = callerBuilder.CreateCall(
      recursive,
      {llvm::ConstantInt::get(i64Type, 4),
       llvm::ConstantInt::get(i64Type, 99)},
      "outer");
  callerBuilder.CreateStore(
      callerBuilder.CreateExtractValue(outer, {0}, "outer.field0"), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(module, options, nullptr);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 0,
                   "field used in recursive icmp condition was removed");
  recursive = module.getFunction("die_self_icmp_recursive");
  ok &= expect(recursive != nullptr,
               "self-icmp recursive function is missing");
  if (recursive != nullptr) {
    ok &= expect(recursive->getReturnType() == structType,
                 "self-icmp struct return changed type");
    ok &= expect(recursive->arg_size() == 2,
                 "self-icmp live parameters changed");
  }
  return ok && verifyOk(module,
                        "module failed verifier after self icmp field test");
}

// 回归：F 直接 `ret {i64, i64} %call_G` 返回 G 的结构体结果，G 的调用点
// 用户是 ReturnInst 而非单下标 ExtractValueInst。按模块定义顺序（G 在前 /
// F 在前）验证：不崩溃、LLVM verifier 通过、不留下 poison 或 dangling
// use，死返回字段可以安全级联裁剪。
bool testDeadInterfaceDirectReturnStructCallOrder(bool gDefinedBeforeF) {
  llvm::LLVMContext context;
  llvm::Module module("die-direct-return-struct", context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *structType =
      llvm::StructType::get(context, {i64Type, i64Type});
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_direct_sink");

  auto makeFunction = [&](llvm::StringRef name) {
    return llvm::Function::Create(
        llvm::FunctionType::get(structType, {i64Type}, false),
        llvm::GlobalValue::InternalLinkage, name, module);
  };
  llvm::Function *functionG = nullptr;
  llvm::Function *functionF = nullptr;
  if (gDefinedBeforeF) {
    functionG = makeFunction("die_direct_g");
    functionF = makeFunction("die_direct_f");
  } else {
    functionF = makeFunction("die_direct_f");
    functionG = makeFunction("die_direct_g");
  }

  llvm::BasicBlock *gEntry =
      llvm::BasicBlock::Create(context, "entry", functionG);
  llvm::IRBuilder<> gBuilder(gEntry);
  llvm::Value *gResult = llvm::PoisonValue::get(structType);
  gResult = gBuilder.CreateInsertValue(gResult, functionG->getArg(0), {0});
  gResult = gBuilder.CreateInsertValue(gResult, functionG->getArg(0), {1});
  gBuilder.CreateRet(gResult);

  // F 直接返回 G 调用的结构体结果（无 ExtractValue/InsertValue 转发）。
  llvm::BasicBlock *fEntry =
      llvm::BasicBlock::Create(context, "entry", functionF);
  llvm::IRBuilder<> fBuilder(fEntry);
  llvm::CallInst *callG =
      fBuilder.CreateCall(functionG, {functionF->getArg(0)}, "call.g");
  fBuilder.CreateRet(callG);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, "die_direct_caller", module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *outer = callerBuilder.CreateCall(
      functionF, {llvm::ConstantInt::get(i64Type, 7)}, "outer");
  callerBuilder.CreateStore(
      callerBuilder.CreateExtractValue(outer, {0}, "outer.field0"), sink);
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(module, options, nullptr);
  bool ok = expect(summary.DeadReturnFieldsRemoved == 2,
                   "direct-return dead fields were not counted");
  functionG = module.getFunction("die_direct_g");
  functionF = module.getFunction("die_direct_f");
  caller = module.getFunction("die_direct_caller");
  ok &= expect(functionG != nullptr && functionF != nullptr &&
                   caller != nullptr,
               "direct-return struct functions are missing");
  if (functionG != nullptr) {
    ok &= expect(functionG->getReturnType()->isIntegerTy(64),
                 "direct-return callee G dead field was not pruned");
    ok &= expect(functionG->arg_size() == 1,
                 "direct-return callee G live parameter changed");
  }
  if (functionF != nullptr) {
    ok &= expect(functionF->getReturnType()->isIntegerTy(64),
                 "direct-return caller F dead field was not pruned");
    ok &= expect(functionF->arg_size() == 1,
                 "direct-return caller F live parameter changed");
  }
  if (functionG != nullptr && functionF != nullptr) {
    llvm::CallBase *callToG = findCallTo(*functionF, "die_direct_g");
    ok &= expect(callToG != nullptr && callToG->getType()->isIntegerTy(64),
                 "F's direct return call to G was not updated");
  }
  if (caller != nullptr && functionF != nullptr) {
    llvm::CallBase *callToF = findCallTo(*caller, "die_direct_f");
    ok &= expect(callToF != nullptr && callToF->getType()->isIntegerTy(64),
                 "external call to F was not updated");
  }
  ok &= expect(!moduleContainsPoisonOperand(module),
               "poison remained after direct-return struct pruning");
  return ok &&
         verifyOk(module,
                  gDefinedBeforeF
                      ? "module failed verifier after direct-return struct "
                        "test (G before F)"
                      : "module failed verifier after direct-return struct "
                        "test (F before G)");
}

bool testDeadInterfaceEliminationDirectReturnStructCallGBeforeF() {
  return testDeadInterfaceDirectReturnStructCallOrder(true);
}

bool testDeadInterfaceEliminationDirectReturnStructCallFBeforeG() {
  return testDeadInterfaceDirectReturnStructCallOrder(false);
}

// 构造单标量 i64 返回的内部 callee 与调用者：returnUnit 非空时挂单项
// !notdec.register.returns；observeReturn 为真时调用点观测返回值。
bool runDeadInterfaceNonAbiScalarReturnCase(
    const std::string &suffix, const std::string &calleeName,
    const char *returnUnit, bool observeReturn, bool sound,
    const std::set<std::string> *abiOutputRegisters, bool expectPruned) {
  llvm::LLVMContext context;
  llvm::Module module("die-non-abi-scalar-" + suffix, context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  const std::string callerName = "die_non_abi_scalar_caller_" + suffix;
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "die_non_abi_scalar_sink_" + suffix);

  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(i64Type, {i64Type}, false),
      llvm::GlobalValue::InternalLinkage, calleeName, module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *r9Value = loadRegister(calleeBuilder, r9, "R9", "r9.value");
  llvm::Value *result =
      calleeBuilder.CreateAdd(r9Value, callee->getArg(0), "result");
  calleeBuilder.CreateRet(result);
  if (returnUnit != nullptr) {
    callee->setMetadata(
        "notdec.register.returns",
        makeRegisterInterfaceMetadataNode(
            context, {{0, 0, returnUnit, 0, 64}}));
  }

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, callerName, module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  llvm::CallInst *call = callerBuilder.CreateCall(
      callee, {llvm::ConstantInt::get(i64Type, 5)}, "callee.ret");
  if (observeReturn) {
    callerBuilder.CreateStore(call, sink);
  }
  callerBuilder.CreateRetVoid();

  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  options.Sound = sound;
  options.AbiOutputRegisters = abiOutputRegisters;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);

  callee = module.getFunction(calleeName);
  caller = module.getFunction(callerName);
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "non-ABI scalar callee/caller missing");
  if (!ok) {
    return false;
  }
  llvm::Type *expectedRet = expectPruned ? voidType : i64Type;
  ok &= expect(
      callee->getReturnType() == expectedRet,
      expectPruned
          ? "unused non-ABI scalar return was not pruned to void"
          : "guarded non-ABI scalar return was pruned to void unexpectedly");
  llvm::MDNode *returnsMd = callee->getMetadata("notdec.register.returns");
  if (expectPruned) {
    ok &= expect(returnsMd == nullptr,
                 "pruned scalar return left stale returns metadata");
    ok &= expect(summary.DeadScalarReturnsRemoved == 1 &&
                     summary.DeadReturnFieldsRemoved == 0,
                 "pruned non-ABI scalar return was not counted in "
                 "DeadScalarReturnsRemoved");
    ok &= expect(!functionHasRegisterRead(*callee, r9),
                 "dead @R9 register read survived void pruning");
  } else {
    ok &= expect(summary.DeadScalarReturnsRemoved == 0 &&
                     summary.DeadReturnFieldsRemoved == 0,
                 "guarded non-ABI scalar return was counted as removed");
    if (returnUnit != nullptr) {
      ok &= expect(returnsMd != nullptr,
                   "guarded scalar return lost its returns metadata");
    }
  }
  llvm::CallBase *newCall = findCallTo(*caller, calleeName);
  ok &= expect(newCall != nullptr && newCall->getType() == expectedRet,
               expectPruned
                   ? "caller call was not updated to void"
                   : "caller call return type changed unexpectedly");
  return ok &&
          verifyOk(module,
                   "module failed verifier after non-ABI scalar return test");
}

// 正例：非变参内部函数返回 i64，returns 元数据为 ABI 外寄存器 R9，全部
// 调用点未使用返回值 -> 裁为 void。负例：ABI 输出寄存器 RAX、存在活跃
// 观测者、缺失元数据、Sound=true、未提供/空 AbiOutputRegisters 均保持 i64。
bool testDeadInterfaceEliminationPrunesDeadNonAbiScalarReturn() {
  std::set<std::string> abiOutputs{"RAX", "RDX", "ZMM0"};
  std::set<std::string> emptyAbiOutputs;
  bool ok = runDeadInterfaceNonAbiScalarReturnCase(
      "prune", "die_non_abi_scalar_callee", "R9", /*observeReturn=*/false,
      /*sound=*/false, &abiOutputs,
      /*expectPruned=*/true);
  ok &= runDeadInterfaceNonAbiScalarReturnCase(
      "keep_abi", "die_non_abi_keep_abi", "RAX", false, false, &abiOutputs,
      false);
  ok &= runDeadInterfaceNonAbiScalarReturnCase(
      "keep_observed", "die_non_abi_keep_observed", "R9", true, false,
      &abiOutputs,
      false);
  ok &= runDeadInterfaceNonAbiScalarReturnCase(
      "keep_missing_md", "die_non_abi_keep_missing_md", nullptr, false, false,
      &abiOutputs, false);
  ok &= runDeadInterfaceNonAbiScalarReturnCase(
      "keep_sound", "die_non_abi_keep_sound", "R9", false, true, &abiOutputs,
      false);
  ok &= runDeadInterfaceNonAbiScalarReturnCase(
      "keep_no_abi", "die_non_abi_keep_no_abi", "R9", false, false, nullptr,
      false);
  // 负例 A：空 ABI 输出集合（模拟无 !notdec.abi 模块）+ ABI 输出 RAX。
  ok &= runDeadInterfaceNonAbiScalarReturnCase(
      "keep_empty_abi", "die_non_abi_keep_empty_abi", "RAX", false, false,
      &emptyAbiOutputs, false);
  return ok;
}

llvm::Metadata *scalarReturnIntMetadata(llvm::LLVMContext &context,
                                        int64_t value) {
  return llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
      llvm::Type::getInt32Ty(context), value));
}

// 构造自定义（可能 malformed）!notdec.register.returns 的单标量返回内部
// callee；除显式附加的 metadata 外一切正常，调用点丢弃返回值。
bool runDeadInterfaceMalformedScalarReturnCase(
    const std::string &suffix, const std::string &calleeName,
    bool vectorReturn,
    const std::function<void(llvm::Function &, llvm::LLVMContext &)>
        &attachReturnsMetadata,
    bool expectPruned) {
  llvm::LLVMContext context;
  llvm::Module module("die-malformed-scalar-" + suffix, context);
  module.setDataLayout("e-p:64:64");
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::Type *returnType = i64Type;
  if (vectorReturn) {
    returnType = llvm::FixedVectorType::get(i64Type, 2);
  }
  (void)createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RAX");

  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(returnType, {}, false),
      llvm::GlobalValue::InternalLinkage, calleeName, module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRet(llvm::Constant::getNullValue(returnType));
  attachReturnsMetadata(*callee, context);

  const std::string callerName = "die_malformed_caller_" + suffix;
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage, callerName, module);
  llvm::BasicBlock *callerEntry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> callerBuilder(callerEntry);
  callerBuilder.CreateCall(callee);
  callerBuilder.CreateRetVoid();

  std::set<std::string> abiOutputs{"RAX", "RDX", "ZMM0"};
  notdec::bin2llvm::DeadInterfaceEliminationOptions options;
  options.AbiOutputRegisters = &abiOutputs;
  notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
      notdec::bin2llvm::runDeadInterfaceElimination(
          module, options, runDeadInterfaceSimplify);

  callee = module.getFunction(calleeName);
  caller = module.getFunction(callerName);
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "malformed scalar callee/caller missing");
  if (!ok) {
    return false;
  }
  llvm::Type *expectedRet = expectPruned ? voidType : returnType;
  ok &= expect(callee->getReturnType() == expectedRet,
               "malformed scalar returns metadata was accepted");
  if (expectPruned) {
    ok &= expect(summary.DeadScalarReturnsRemoved == 1 &&
                     summary.DeadReturnFieldsRemoved == 0,
                 "malformed scalar prune count mismatch");
  } else {
    ok &= expect(summary.DeadScalarReturnsRemoved == 0 &&
                     summary.DeadReturnFieldsRemoved == 0,
                 "malformed scalar return was counted as removed");
  }
  llvm::CallBase *newCall = findCallTo(*caller, calleeName);
  ok &= expect(
      newCall != nullptr && newCall->getType() == expectedRet,
      "malformed scalar caller call return type changed unexpectedly");
  return ok &&
         verifyOk(module,
                  "module failed verifier after malformed scalar return test");
}

// 负例 B：3-operand entry、空 unit 字符串、小写 "rax"、非整型返回类型，
// 以及 kind/fieldIndex/offset/size 非法或模块内不存在的 unit 都必须保守保留。
bool testDeadInterfaceEliminationRejectsMalformedScalarReturnMetadata() {
  auto attachEntry =
      [](llvm::Function &callee, llvm::LLVMContext &context,
         std::initializer_list<llvm::Metadata *> fields) {
        llvm::MDNode *entry = llvm::MDNode::get(
            context,
            llvm::ArrayRef<llvm::Metadata *>(fields.begin(), fields.size()));
        callee.setMetadata("notdec.register.returns",
                           llvm::MDNode::get(context, {entry}));
      };
  bool ok = runDeadInterfaceMalformedScalarReturnCase(
      "three_operands", "die_malformed_three_operands", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "R9")});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "empty_unit", "die_malformed_empty_unit", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, ""),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 64)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "lowercase_rax", "die_malformed_lowercase_rax", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "rax"),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 64)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "vector_return", "die_malformed_vector_return", /*vectorReturn=*/true,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "R9"),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 64)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "wrong_kind", "die_malformed_wrong_kind", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 1),
                     llvm::MDString::get(context, "R9"),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 64)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "wrong_field_index", "die_malformed_wrong_field_index", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 1),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "R9"),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 64)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "negative_offset", "die_malformed_negative_offset", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "R9"),
                     scalarReturnIntMetadata(context, -1),
                     scalarReturnIntMetadata(context, 64)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "zero_size", "die_malformed_zero_size", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "R9"),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "size_exceeds_ret", "die_malformed_size_exceeds_ret", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "R9"),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 65)});
      },
      false);
  ok &= runDeadInterfaceMalformedScalarReturnCase(
      "unknown_unit", "die_malformed_unknown_unit", false,
      [&](llvm::Function &callee, llvm::LLVMContext &context) {
        attachEntry(callee, context,
                    {scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 0),
                     llvm::MDString::get(context, "R10"),
                     scalarReturnIntMetadata(context, 0),
                     scalarReturnIntMetadata(context, 64)});
      },
      false);
  return ok;
}

// 负例 C：候选函数体内含 musttail 调用时，返回类型不得改写（scalar 与
// struct 返回均保持原样），否则会生成 musttail call i64 ...; ret void 等
// 非法 IR。
bool testDeadInterfaceEliminationGuardsMustTailReturn() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("die-musttail-scalar", context);
    module.setDataLayout("e-p:64:64");
    auto *i64Type = llvm::Type::getInt64Ty(context);
    auto *voidType = llvm::Type::getVoidTy(context);
    (void)createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RAX");

    llvm::Function *target = llvm::Function::Create(
        llvm::FunctionType::get(i64Type, {}, false),
        llvm::GlobalValue::ExternalLinkage, "die_musttail_target", module);
    llvm::Function *callee = llvm::Function::Create(
        llvm::FunctionType::get(i64Type, {}, false),
        llvm::GlobalValue::InternalLinkage, "die_musttail_callee", module);
    llvm::BasicBlock *calleeEntry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> calleeBuilder(calleeEntry);
    llvm::CallInst *tail = calleeBuilder.CreateCall(target, {}, "tail.result");
    tail->setTailCallKind(llvm::CallInst::TCK_MustTail);
    calleeBuilder.CreateRet(tail);
    callee->setMetadata(
        "notdec.register.returns",
        makeRegisterInterfaceMetadataNode(context, {{0, 0, "R9", 0, 64}}));

    llvm::Function *caller = llvm::Function::Create(
        llvm::FunctionType::get(voidType, {}, false),
        llvm::GlobalValue::ExternalLinkage, "die_musttail_root", module);
    llvm::BasicBlock *callerEntry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> callerBuilder(callerEntry);
    callerBuilder.CreateCall(callee);
    callerBuilder.CreateRetVoid();

    std::set<std::string> abiOutputs{"RAX", "RDX", "ZMM0"};
    notdec::bin2llvm::DeadInterfaceEliminationOptions options;
    options.AbiOutputRegisters = &abiOutputs;
    notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
        notdec::bin2llvm::runDeadInterfaceElimination(
            module, options, runDeadInterfaceSimplify);

    callee = module.getFunction("die_musttail_callee");
    caller = module.getFunction("die_musttail_root");
    ok &= expect(callee != nullptr && caller != nullptr,
                 "musttail scalar callee/caller missing");
    if (callee != nullptr) {
      ok &= expect(callee->getReturnType()->isIntegerTy(64),
                   "musttail function scalar return type was rewritten");
      ok &= expect(callee->getMetadata("notdec.register.returns") != nullptr,
                   "musttail function lost its returns metadata");
    }
    if (caller != nullptr) {
      llvm::CallBase *newCall = findCallTo(*caller, "die_musttail_callee");
      ok &= expect(newCall != nullptr && newCall->getType()->isIntegerTy(64),
                   "musttail function caller call return type changed");
    }
    ok &= expect(summary.DeadScalarReturnsRemoved == 0 &&
                     summary.DeadReturnFieldsRemoved == 0,
                 "musttail function scalar return was counted as removed");
    ok &= verifyOk(module,
                   "module failed verifier after musttail scalar return test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("die-musttail-struct", context);
    module.setDataLayout("e-p:64:64");
    auto *i64Type = llvm::Type::getInt64Ty(context);
    auto *voidType = llvm::Type::getVoidTy(context);
    auto *structType = llvm::StructType::get(context, {i64Type, i64Type});

    llvm::Function *target = llvm::Function::Create(
        llvm::FunctionType::get(structType, {}, false),
        llvm::GlobalValue::ExternalLinkage, "die_musttail_struct_target",
        module);
    llvm::Function *callee = llvm::Function::Create(
        llvm::FunctionType::get(structType, {}, false),
        llvm::GlobalValue::InternalLinkage, "die_musttail_struct_callee",
        module);
    llvm::BasicBlock *calleeEntry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> calleeBuilder(calleeEntry);
    llvm::CallInst *tail =
        calleeBuilder.CreateCall(target, {}, "tail.struct");
    tail->setTailCallKind(llvm::CallInst::TCK_MustTail);
    calleeBuilder.CreateRet(tail);

    llvm::Function *caller = llvm::Function::Create(
        llvm::FunctionType::get(voidType, {}, false),
        llvm::GlobalValue::ExternalLinkage, "die_musttail_struct_root",
        module);
    llvm::BasicBlock *callerEntry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> callerBuilder(callerEntry);
    auto *sink = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "die_musttail_struct_sink");
    llvm::CallInst *call = callerBuilder.CreateCall(callee);
    callerBuilder.CreateStore(
        callerBuilder.CreateExtractValue(call, {0}), sink);
    callerBuilder.CreateRetVoid();

    notdec::bin2llvm::DeadInterfaceEliminationOptions options;
    notdec::bin2llvm::DeadInterfaceEliminationSummary summary =
        notdec::bin2llvm::runDeadInterfaceElimination(
            module, options, runDeadInterfaceSimplify);

    callee = module.getFunction("die_musttail_struct_callee");
    ok &= expect(callee != nullptr, "musttail struct callee missing");
    if (callee != nullptr) {
      ok &= expect(callee->getReturnType() == structType,
                   "musttail function struct return type was rewritten");
    }
    ok &= expect(summary.DeadReturnFieldsRemoved == 0 &&
                     summary.DeadScalarReturnsRemoved == 0,
                 "musttail struct return field was counted as removed");
    ok &= verifyOk(module,
                   "module failed verifier after musttail struct return test");
  }
  return ok;
}

// 端到端：内部 callee 仅在一条路径写 R9，另一条路径保留入口值
// （MayBeEntry(@R9)!=0）。非 Sound 模式下 caller 的 R9 观察只能落边界读，
// callee 保持单 RAX 返回，不能被撑成 {RAX, R9} 结构体；Sound 模式仍保留
// 原有把 R9 作为返回字段的行为。
bool runTier2NonAbiPartialPathInterfaceCase(bool sound) {
  llvm::LLVMContext context;
  llvm::Module module(sound ? "interface-tier2-nonabi-partial-sound"
                            : "interface-tier2-nonabi-partial",
                      context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *sinkRax = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tier2_partial_sink_rax");
  auto *sinkR9 = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tier2_partial_sink_r9");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tier2_partial_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_partial_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *write =
        llvm::BasicBlock::Create(context, "write", callee);
    llvm::BasicBlock *keep =
        llvm::BasicBlock::Create(context, "keep", callee);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", callee);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, write, keep);
    llvm::IRBuilder<> writeBuilder(write);
    storeRegister(writeBuilder, r9, llvm::ConstantInt::get(i64, 42), "R9");
    writeBuilder.CreateBr(merge);
    llvm::IRBuilder<> keepBuilder(keep);
    keepBuilder.CreateBr(merge);
    llvm::IRBuilder<> mergeBuilder(merge);
    storeRegister(mergeBuilder, rax, llvm::ConstantInt::get(i64, 7), "RAX");
    mergeBuilder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_partial_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(callee);
    llvm::Value *returnedRax =
        loadRegister(builder, rax, "RAX", "returned.rax");
    builder.CreateStore(returnedRax, sinkRax);
    llvm::Value *returnedR9 =
        loadRegister(builder, r9, "R9", "returned.r9");
    builder.CreateStore(returnedR9, sinkR9);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions options;
  options.Sound = sound;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module, options);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("tier2_partial_callee");
  caller = module.getFunction("tier2_partial_caller");
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "tier2 partial-path interface functions are missing");
  if (!ok) {
    return false;
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "tier2 partial-path interface left boundary nodes");
  if (!sound) {
    ok &= expect(!callee->getReturnType()->isStructTy(),
                 "partial-path R9 widened callee return to a struct");
    ok &= expect(callee->getReturnType()->isIntegerTy(64),
                 "partial-path callee lost its single ABI i64 return");
    ok &= expect(functionHasRegisterRead(*caller, r9),
                 "caller lost its honest R9 boundary register read");
    ok &= expect(!functionHasRegisterRead(*callee, r9),
                 "partial-path callee still contains an @R9 register read");
  } else {
    ok &= expect(callee->getReturnType()->isStructTy(),
                 "sound mode dropped the partial-path R9 return slot");
    if (auto *structType =
            llvm::dyn_cast<llvm::StructType>(callee->getReturnType())) {
      ok &= expect(structType->getNumElements() == 2,
                   "sound mode callee return does not have RAX and R9 slots");
      for (unsigned index = 0; index < structType->getNumElements(); ++index) {
        ok &= expect(structType->getElementType(index)->isIntegerTy(64),
                     "sound mode callee return slot is not i64");
      }
    }
    ok &= expect(!functionHasRegisterRead(*caller, r9),
                 "sound mode caller still reads @R9 instead of the return "
                 "slot");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after tier2 partial-path interface");
}

bool testTier2NonAbiPartialPathAndSoftIndirectDoNotWidenInternalReturnEndToEnd() {
  bool ok = runTier2NonAbiPartialPathInterfaceCase(/*sound=*/false);
  ok &= runTier2NonAbiPartialPathInterfaceCase(/*sound=*/true);
  return ok;
}

void attachZmm01FloatInterfaceTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__zmm01_float_interface_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  auto addFloat = [&](const std::string &name, bool input, bool output) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 4;
    entry.MaxSize = 8;
    entry.MetaType = "float";
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    entry.Storage.Space = "register";
    if (input) {
      abi.Inputs.push_back(entry);
    }
    if (output) {
      abi.Outputs.push_back(entry);
    }
  };
  addFloat("XMM0_Qa", true, true);
  addFloat("XMM1_Qa", true, true);
  for (const char *name : {"XMM0", "XMM1"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    killed.Storage.Space = "register";
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 端到端复现 vim FUN_132cf0 -> FUN_16d8d0：外层先调纯整数 helper
// （内调 free + 早退），再调含间接浮点猜测的 consumer。indirect call_in 的
// Soft 观察不得洗白成 Hard，纯整数 helper 必须保持 void/i64，不能长出
// double 返回字段或 @ZMM1 gap_read。
bool testIndirectFloatArgGuessDoesNotPolluteIntegerHelperWithDoubleReturnEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-float-helper", context);
  module.setDataLayout("e-p:64:64");
  attachZmm01FloatInterfaceTestAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *zmm1 =
      createRegisterGlobal(module, "ZMM1", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_float_condition");
  auto *indirectFp = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_float_fp");
  llvm::FunctionCallee freeFn = module.getOrInsertFunction(
      "free", llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                      {ptrType}, false));

  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "indirect_float_helper",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", helper);
    llvm::BasicBlock *callBlock =
        llvm::BasicBlock::Create(context, "call", helper);
    llvm::BasicBlock *early =
        llvm::BasicBlock::Create(context, "early", helper);
    llvm::BasicBlock *done =
        llvm::BasicBlock::Create(context, "done", helper);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, callBlock, early);
    llvm::IRBuilder<> callBuilder(callBlock);
    callBuilder.CreateCall(freeFn, {llvm::ConstantPointerNull::get(ptrType)});
    callBuilder.CreateBr(done);
    llvm::IRBuilder<> earlyBuilder(early);
    earlyBuilder.CreateBr(done);
    llvm::IRBuilder<> doneBuilder(done);
    doneBuilder.CreateRetVoid();
  }

  llvm::Function *consumer = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "indirect_float_consumer",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", consumer));
    builder.CreateCall(llvm::FunctionType::get(voidType, {}, false),
                       indirectFp, {});
    builder.CreateRetVoid();
  }

  llvm::Function *outer = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "indirect_float_outer",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", outer));
    builder.CreateCall(helper);
    builder.CreateCall(consumer);
    builder.CreateRetVoid();
  }
  (void)i64;
  (void)zmm0;

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "indirect_float_consumer";
  hint.Block = "entry";
  hint.Indirect = true;
  hint.Occurrence = 0;
  hint.Params = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"ZMM1", 64}};
  hint.Returns = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{};

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(demand.IrUnchanged,
                   "indirect float helper demand analysis modified module");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "indirect float helper rewrite left boundary nodes");
  helper = module.getFunction("indirect_float_helper");
  consumer = module.getFunction("indirect_float_consumer");
  outer = module.getFunction("indirect_float_outer");
  ok &= expect(helper != nullptr && consumer != nullptr && outer != nullptr,
               "indirect float helper functions are missing");
  if (!ok) {
    return false;
  }
  llvm::Type *helperReturn = helper->getReturnType();
  ok &= expect(helperReturn->isVoidTy() || helperReturn->isIntegerTy(64),
               "integer helper grew a non-void/i64 return type");
  ok &= expect(!helperReturn->isFloatingPointTy() &&
                   !helperReturn->isStructTy(),
               "integer helper grew a double/struct float return field");
  ok &= expect(!functionHasRegisterRead(*helper, zmm1),
               "integer helper kept an @ZMM1 register read/gap_read");
  for (llvm::Function *function : {helper, consumer, outer}) {
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      ok &= expect(!(inst.getName().contains("ZMM1") &&
                     inst.getName().contains("gap_read")),
                   "module kept a named ZMM1 gap_read");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect float helper test");
}

// 端到端正例 1（FUN_222900 经典形态）：callee 的 R10 只沿 entry -> join
// 的条件 PHI 入臂后被 store 消费；caller 仅调用 callee。Phase 2 阻断 R10 进
// EntryDemanded 后，Phase 3 必须给 callee 留 1 条局部 @R10 读，且 callee/caller
// 都不长出 R10 形参、caller 不出现传播出来的 R10 读。
bool testConditionalNonAbiEntryR10ClassicPhiContainmentEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-conditional-r10-classic-phi", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "e2e_conditional_r10_condition");
  auto *localSource = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "e2e_conditional_r10_local_source");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "e2e_conditional_r10_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "e2e_conditional_r10_callee", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *join =
        llvm::BasicBlock::Create(context, "join", callee);
    llvm::BasicBlock *compute =
        llvm::BasicBlock::Create(context, "compute", callee);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *r10Entry =
        loadRegister(entryBuilder, r10, "R10", "R10.entry");
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, join, compute);
    llvm::IRBuilder<> computeBuilder(compute);
    llvm::Value *local = computeBuilder.CreateLoad(i64, localSource, "local");
    computeBuilder.CreateBr(join);
    llvm::IRBuilder<> joinBuilder(join);
    llvm::PHINode *phi = joinBuilder.CreatePHI(i64, 2, "R10.phi");
    phi->addIncoming(r10Entry, entry);
    phi->addIncoming(local, compute);
    llvm::Value *low = joinBuilder.CreateTrunc(phi, i32, "R10.low");
    joinBuilder.CreateStore(low, sink);
    joinBuilder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "e2e_conditional_r10_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  callee = module.getFunction("e2e_conditional_r10_callee");
  caller = module.getFunction("e2e_conditional_r10_caller");
  bool ok = expect(callee != nullptr && caller != nullptr,
                   "conditional R10 end-to-end functions missing");
  if (!ok) {
    return false;
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "conditional R10 classic phi left boundary nodes");
  ok &= expect(callee->arg_size() == 0 && caller->arg_size() == 0,
               "conditional R10 classic phi formed an R10 parameter");
  ok &= expect(countRegisterReadsOfGlobalInFunction(*callee, r10) == 1,
               "conditional R10 callee did not keep exactly one local read");
  ok &= expect(countRegisterReadsOfGlobalInFunction(*caller, r10) == 0,
               "conditional R10 caller received a propagated R10 read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after conditional R10 classic phi "
                   "interface test");
}

// 端到端正例 2：select 单臂消费 R10 同样走条件入口读阻断，Phase 3 只留
// 1 条局部 @R10 读，不建 R10 形参。
bool testConditionalNonAbiEntryR10SelectContainmentEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-conditional-r10-select", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "e2e_conditional_select_r10_condition");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "e2e_conditional_select_r10_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "e2e_conditional_select_r10_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *r10Entry = loadRegister(builder, r10, "R10", "R10.entry");
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    llvm::Value *selected =
        builder.CreateSelect(take, r10Entry, llvm::ConstantInt::get(i64, 0),
                             "R10.select");
    builder.CreateStore(selected, sink);
    builder.CreateRetVoid();
  }
  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  callee = module.getFunction("e2e_conditional_select_r10_callee");
  bool ok = expect(callee != nullptr,
                   "conditional select R10 callee missing");
  if (!ok) {
    return false;
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "conditional select R10 left boundary nodes");
  ok &= expect(callee->arg_size() == 0,
               "conditional select R10 formed an R10 parameter");
  ok &= expect(countRegisterReadsOfGlobalInFunction(*callee, r10) == 1,
               "conditional select R10 callee did not keep one local read");
  return ok && verifyOk(module,
                        "module failed verifier after conditional select R10 "
                        "interface test");
}

// 端到端负例：入口块直接消费（单路径/双分支全消费）R10 必须保留 i64 形参。
bool testUnconditionalNonAbiEntryR10KeepsParamEndToEnd() {
  auto runCase = [](bool bothBranches, llvm::StringRef moduleName,
                    llvm::StringRef functionName) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    module.setDataLayout("e-p:64:64");
    attachTestAbiWithInputs(module, {"RDI"});
    llvm::Type *i1 = llvm::Type::getInt1Ty(context);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    (void)createRegisterGlobal(module, "RDI");
    (void)createRegisterGlobal(module, "RAX");
    (void)createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    auto *condition = new llvm::GlobalVariable(
        module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (functionName + "_condition").str());
    auto *sinkThen = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (functionName + "_sink_then").str());
    auto *sinkElse = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (functionName + "_sink_else").str());
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *callee = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, functionName.str(),
        module);
    if (!bothBranches) {
      llvm::IRBuilder<> builder(
          llvm::BasicBlock::Create(context, "entry", callee));
      llvm::Value *r10Entry = loadRegister(builder, r10, "R10", "R10.entry");
      builder.CreateStore(r10Entry, sinkThen);
      builder.CreateRetVoid();
    } else {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", callee);
      llvm::BasicBlock *thenBlock =
          llvm::BasicBlock::Create(context, "then", callee);
      llvm::BasicBlock *elseBlock =
          llvm::BasicBlock::Create(context, "else", callee);
      llvm::BasicBlock *merge =
          llvm::BasicBlock::Create(context, "merge", callee);
      llvm::IRBuilder<> entryBuilder(entry);
      llvm::Value *r10Entry =
          loadRegister(entryBuilder, r10, "R10", "R10.entry");
      llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
      entryBuilder.CreateCondBr(take, thenBlock, elseBlock);
      llvm::IRBuilder<> thenBuilder(thenBlock);
      thenBuilder.CreateStore(r10Entry, sinkThen);
      thenBuilder.CreateBr(merge);
      llvm::IRBuilder<> elseBuilder(elseBlock);
      elseBuilder.CreateStore(r10Entry, sinkElse);
      elseBuilder.CreateBr(merge);
      llvm::IRBuilder<> mergeBuilder(merge);
      mergeBuilder.CreateRetVoid();
    }
    notdec::bin2llvm::runNativeLocalRegisterSSA(module);
    if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
        notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
    if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    callee = module.getFunction(functionName);
    bool ok = expect(callee != nullptr, "unconditional R10 callee missing");
    if (!ok) {
      return false;
    }
    ok &= expect(summary.RemainingBoundaryNodes == 0,
                 "unconditional R10 left boundary nodes");
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getName().starts_with("R10") &&
                     callee->getArg(0)->getType() == i64,
                 "unconditional R10 did not form its i64 parameter");
    ok &= expect(!functionHasRegisterRead(*callee, r10),
                 "unconditional R10 kept a register read");
    return ok &&
           verifyOk(module,
                    "module failed verifier after unconditional R10 "
                    "interface test");
  };
  bool ok = runCase(/*bothBranches=*/false, "interface-unconditional-r10",
                    "e2e_unconditional_r10_callee");
  ok &= runCase(/*bothBranches=*/true, "interface-allbranch-r10",
                "e2e_allbranch_r10_callee");
  return ok;
}

// x86-64 测试 ABI：@R15 为 ABI Unaffected。preserveLow32=false 时 storage
// 名 "R15" 给出全 64 位 preserved mask；preserveLow32=true 时用视图名
// "s15"（Space/Offset 与 @R15 重合解析回同一寄存器），使 abiStorageViewWidth
// 得到 32 位，从而只保留低 32 位；高 32 位未保留。
void attachX64R15PreservedTestAbi(llvm::Module &module,
                                  const char *prototypeName,
                                  bool preserveLow32) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "RDI";
  abi.Inputs.push_back(input);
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
  notdec::bin2llvm::NativeAbiEffect unaffected;
  unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
  unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  unaffected.Storage.Name = preserveLow32 ? "s15" : "R15";
  unaffected.Storage.Space = "register";
  unaffected.Storage.Offset = 0;
  abi.Effects.push_back(unaffected);
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 逃逸帧上拆分重组 partial_read 保存的公共构造：
//   or (shl (zext partial_read.i64.i32(@R15, 32), 32),
//          (zext partial_read.i64.i32(@R15, 0)))
// 存入无重叠 load 的 frame+80，frame+16 经 ptrtoint 逃逸。正例 R15 全宽
// preserved：死保存与两条 partial_read 都必须删除；负例 R15 仅低 32 位
// preserved：高位 partial_read 超出 preserved mask，保存与寄存器读必须保留。
bool runEscapedFrameSplitPartialReadSaveCase(bool preserveLow32,
                                             const char *moduleName,
                                             const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachX64R15PreservedTestAbi(
      module, "__x64_r15_split_partial_read_test", preserveLow32);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  // 给 RSP 一个与 @R15 不重叠的偏移，避免 ABI 视图名 "s15" 的重叠解析
  // 在 @R15 与 @RSP 之间产生不确定结果。
  (void)createRegisterGlobal(module, "RSP", i64, 0x1000, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      "r15_split_partial_read_escape_sink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i32, 64, 32);
  llvm::Value *high = builder.CreateCall(
      partialRead, {r15, llvm::ConstantInt::get(i64, 32)},
      "r15.high.partial");
  llvm::Value *low = builder.CreateCall(
      partialRead, {r15, llvm::ConstantInt::get(i64, 0)},
      "r15.low.partial");
  llvm::Value *highWide = builder.CreateZExt(high, i64, "r15.high.ext");
  llvm::Value *highShifted = builder.CreateShl(
      highWide, llvm::ConstantInt::get(i64, 32), "r15.high.shl");
  llvm::Value *lowWide = builder.CreateZExt(low, i64, "r15.low.ext");
  llvm::Value *assembled =
      builder.CreateOr(highShifted, lowWide, "r15.reassembled");
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 128), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  llvm::Value *savedAddress = builder.CreateAdd(
      base, builder.getInt64(80), "r15.saved.address");
  llvm::Value *slot =
      builder.CreateIntToPtr(savedAddress, ptrType, "r15.saved.slot");
  builder.CreateStore(assembled, slot);
  llvm::Value *escaped =
      builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
  builder.CreateCall(escapeSink, {escaped});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(64);
  llvm::APInt zero(64, 0);
  overrideInterfaceSummaryMasks(*function, "R15", zero, full, zero);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  function = module.getFunction(functionName);
  bool ok = expect(function != nullptr,
                   "split partial_read R15 function is missing");
  if (function == nullptr) {
    return false;
  }
  unsigned remainingStores = 0;
  for (const llvm::Instruction &inst : llvm::instructions(*function)) {
    remainingStores += llvm::isa<llvm::StoreInst>(inst) ? 1 : 0;
  }
  if (!preserveLow32) {
    ok &= expect(remainingStores == 0,
                 "split partial_read R15 dead save was not erased");
    ok &= expect(!hasRegisterReadInstructionNamed(*function, "R15"),
                 "split partial_read R15 dead save kept a register read");
    ok &= expect(countRegisterReadsOfGlobalInFunction(*function, r15) == 0,
                 "split partial_read R15 dead save kept partial_read calls");
  } else {
    ok &= expect(remainingStores == 1,
                 "high 32 unpreserved R15 split save was mistakenly erased");
    ok &= expect(hasRegisterReadInstructionNamed(*function, "R15"),
                 "high 32 unpreserved R15 split save lost its register read");
    ok &= expect(countRegisterReadsOfGlobalInFunction(*function, r15) == 2,
                 "high 32 unpreserved R15 split save dropped partial_reads");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after split partial_read R15 test");
}

// 正例：逃逸帧上已证保留全 64 位 R15 的拆分 partial_read（offset 32/0）
// 重组死序言保存被清理，且对应 partial_read 被连带删除。
bool testEscapedFrameSplitPartialReadR15SaveErased() {
  return runEscapedFrameSplitPartialReadSaveCase(
      /*preserveLow32=*/false, "interface-x64-r15-split-partial-read",
      "x64_r15_split_partial_read_callee");
}

// 负例：同形态但 R15 仅低 32 位 preserved（高 32 位未保留）→ 高位段超出
// preserved mask，死保存与 R15 寄存器读都必须保留。
bool testEscapedFrameSplitPartialReadR15SaveKeptWhenHighUnpreserved() {
  return runEscapedFrameSplitPartialReadSaveCase(
      /*preserveLow32=*/true, "interface-x64-r15-split-partial-read-low32",
      "x64_r15_split_partial_read_low32_callee");
}

// 伴随正例（低 32 位对照）：逃逸帧上仅低 32 位 partial_read(@R15, 0) 的
// 死序言保存；preserveLow32=true 时低 32 位必须被解析到 preserved，保存与
// partial_read 都必须清理，直接证明负例依赖的低 32 位 preserved 覆盖生效。
bool testEscapedFrameLow32PartialReadR15SaveErased() {
  llvm::LLVMContext context;
  llvm::Module module("interface-x64-r15-low32-partial-read", context);
  module.setDataLayout("e-p:64:64");
  attachX64R15PreservedTestAbi(
      module, "__x64_r15_low32_partial_read_test", /*preserveLow32=*/true);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  (void)createRegisterGlobal(module, "RSP", i64, 0x1000, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      "r15_low32_partial_read_escape_sink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "x64_r15_low32_partial_read_callee", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, ptrType, i32, 64, 32);
  llvm::Value *low = builder.CreateCall(
      partialRead, {r15, llvm::ConstantInt::get(i64, 0)},
      "r15.low.partial");
  llvm::Value *lowWide = builder.CreateZExt(low, i64, "r15.low.ext");
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 128), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  llvm::Value *savedAddress = builder.CreateAdd(
      base, builder.getInt64(80), "r15.saved.address");
  llvm::Value *slot =
      builder.CreateIntToPtr(savedAddress, ptrType, "r15.saved.slot");
  builder.CreateStore(lowWide, slot);
  llvm::Value *escaped =
      builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
  builder.CreateCall(escapeSink, {escaped});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(64);
  llvm::APInt zero(64, 0);
  overrideInterfaceSummaryMasks(*function, "R15", zero, full, zero);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  function = module.getFunction("x64_r15_low32_partial_read_callee");
  bool ok = expect(function != nullptr,
                   "low32 partial_read R15 function is missing");
  if (function == nullptr) {
    return false;
  }
  unsigned remainingStores = 0;
  for (const llvm::Instruction &inst : llvm::instructions(*function)) {
    remainingStores += llvm::isa<llvm::StoreInst>(inst) ? 1 : 0;
  }
  ok &= expect(remainingStores == 0,
               "low 32 preserved R15 dead save was not erased");
  ok &= expect(!hasRegisterReadInstructionNamed(*function, "R15"),
               "low 32 preserved R15 dead save kept a register read");
  ok &= expect(countRegisterReadsOfGlobalInFunction(*function, r15) == 0,
               "low 32 preserved R15 dead save kept partial_read calls");
  return ok &&
         verifyOk(module,
                  "module failed verifier after low32 partial_read R15 test");
}

enum class EpilogueOffsetTailCallMode {
  DeadEpilogueFlags,
  BranchConditionEscape,
  MemoryStoreEscape,
};

struct EpilogueOffsetTailCallFixture {
  llvm::Function *Caller = nullptr;
  llvm::WeakTrackingVH Store8;
  std::string CalleeName;
};

// 构造非叶尾调用函数：入口 RSP + (-136) 再 + 88 得到
// EntryStackPointer - 48（Base == nullptr，Offset != 0），可按模式喂给
// 尾声标志链或真实逃逸用户；尾调用传出 [RSP.entry+8] store 后无条件
// 分支到 common.ret。
EpilogueOffsetTailCallFixture createEpilogueOffsetTailCallCaller(
    llvm::Module &module, EpilogueOffsetTailCallMode mode,
    const char *callerName, const char *calleeName) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(callerName) + ".sink").str());
  llvm::Function *callee =
      createTailCallStackCallee(module, rsp, sink, calleeName);
  {
    llvm::IRBuilder<> flagClobber(callee->getEntryBlock().getTerminator());
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), sf);
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), zf);
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), pf);
  }

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *commonRet =
      llvm::BasicBlock::Create(context, "common.ret", caller);
  llvm::BasicBlock *thenBlock = nullptr;
  llvm::BasicBlock *elseBlock = nullptr;
  llvm::BasicBlock *tailBlock = entry;
  if (mode == EpilogueOffsetTailCallMode::BranchConditionEscape) {
    thenBlock = llvm::BasicBlock::Create(context, "branch.then", caller);
    elseBlock = llvm::BasicBlock::Create(context, "branch.else", caller);
    tailBlock = llvm::BasicBlock::Create(context, "tail.call", caller);
  }

  llvm::IRBuilder<> builder(entry);
  llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
  storeRegister(builder, rsp, callerRsp, "RSP");
  llvm::Function *sideEffect = llvm::cast<llvm::Function>(
      module
          .getOrInsertFunction(
              (llvm::Twine(callerName) + ".side_effect").str(),
              llvm::FunctionType::get(voidType, {}, false))
          .getCallee());
  builder.CreateCall(sideEffect, {});
  llvm::Value *entryMinus = builder.CreateAdd(
      callerRsp, llvm::ConstantInt::getSigned(i64Type, -136),
      "epilogue.entry.minus136");
  llvm::Value *offset48 = builder.CreateAdd(
      entryMinus, llvm::ConstantInt::get(i64Type, 88), "epilogue.offset48");

  if (mode == EpilogueOffsetTailCallMode::DeadEpilogueFlags) {
    llvm::Value *sfLshr = builder.CreateLShr(
        offset48, llvm::ConstantInt::get(i64Type, 63), "epilogue.sf.lshr");
    llvm::Value *sfValue =
        builder.CreateTrunc(sfLshr, i8Type, "epilogue.sf");
    storeRegister(builder, sf, sfValue, "SF", 1);
    llvm::Value *zfCmp = builder.CreateICmpEQ(
        offset48, llvm::ConstantInt::get(i64Type, 0), "epilogue.zf.cmp");
    llvm::Value *zfValue = builder.CreateZExt(zfCmp, i8Type, "epilogue.zf");
    storeRegister(builder, zf, zfValue, "ZF", 1);
    llvm::Value *pfTrunc =
        builder.CreateTrunc(offset48, i8Type, "epilogue.pf.trunc");
    llvm::Function *ctpop = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::ctpop, {i8Type});
    llvm::Value *pfPop =
        builder.CreateCall(ctpop, {pfTrunc}, "epilogue.pf.pop");
    llvm::Value *pfAnd = builder.CreateAnd(
        pfPop, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf.and");
    llvm::Value *pfValue = builder.CreateXor(
        pfAnd, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf");
    storeRegister(builder, pf, pfValue, "PF", 1);
  } else if (mode == EpilogueOffsetTailCallMode::BranchConditionEscape) {
    llvm::Value *cmp = builder.CreateICmpEQ(
        offset48, llvm::ConstantInt::get(i64Type, 0),
        "epilogue.branch.cmp");
    builder.CreateCondBr(cmp, thenBlock, elseBlock);
    builder.SetInsertPoint(tailBlock);
  } else if (mode == EpilogueOffsetTailCallMode::MemoryStoreEscape) {
    auto *normalMemory = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (llvm::Twine(callerName) + ".epilogue.mem").str());
    builder.CreateStore(offset48, normalMemory);
  }

  llvm::Value *ptr8 = builder.CreateIntToPtr(
      builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                        "outgoing.stack8.address"),
      ptrType, "outgoing.stack8.ptr");
  llvm::StoreInst *store8 = builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), ptr8);
  llvm::CallInst *tail = builder.CreateCall(callee);
  tail->setTailCall(true);
  builder.CreateBr(commonRet);
  if (mode == EpilogueOffsetTailCallMode::BranchConditionEscape) {
    builder.SetInsertPoint(thenBlock);
    builder.CreateBr(tailBlock);
    builder.SetInsertPoint(elseBlock);
    builder.CreateBr(tailBlock);
  }
  builder.SetInsertPoint(commonRet);
  builder.CreateRetVoid();

  EpilogueOffsetTailCallFixture fixture;
  fixture.Caller = caller;
  fixture.Store8 = llvm::WeakTrackingVH(store8);
  fixture.CalleeName = calleeName;
  return fixture;
}

// 正例：EntryStackPointer - 48（Offset != 0）仅流入 lshr/icmp/trunc 尾声
// 标志链并写到 @SF/@ZF/@PF；全函数入口栈地址逃逸检查必须放行，尾调用传出
// [RSP.entry+8] store 与 @RSP 读均被清理。
bool testEpilogueOffsetFlagsAllowTailStoreCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-call-epilogue-offset-flags", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  EpilogueOffsetTailCallFixture fixture = createEpilogueOffsetTailCallCaller(
      module, EpilogueOffsetTailCallMode::DeadEpilogueFlags,
      "epilogue_offset_caller", "epilogue_offset_callee");
  llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(
      summary.RemainingBoundaryNodes == 0,
      "epilogue-offset flags tail call left boundary nodes");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) ==
                   nullptr,
               "epilogue-offset flags tail call kept the [RSP.entry+8] store");
  llvm::Function *caller = module.getFunction("epilogue_offset_caller");
  ok &= expect(caller != nullptr, "epilogue-offset flags caller is missing");
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "epilogue_offset_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "epilogue-offset flags tail call lost its stack argument");
    if (call != nullptr) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "epilogue-offset flags tail call lost its tail marker");
      const auto *stackArg =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      ok &= expect(stackArg != nullptr && stackArg->getBitWidth() == 64 &&
                       stackArg->getZExtValue() == 0x1122334455667788ULL,
                   "epilogue-offset flags tail call lost the written stack "
                   "argument value");
    }
  }
  ok &= expect(rsp != nullptr && countLoadsOfGlobal(module, rsp) == 0,
               "epilogue-offset flags tail call kept a residual %RSP load");
  return ok &&
         verifyOk(module,
                  "module failed verifier after epilogue-offset flags test");
}

// 负例：同样的 EntryStackPointer - 48，但 icmp eq 0 驱动条件分支，或将该值
// 写入普通内存。真实逃逸必须保守阻止 [RSP.entry+8] 传出 store 的清理。
bool testEpilogueOffsetEscapesKeepTailStackStore() {
  auto runCase = [](EpilogueOffsetTailCallMode mode, const char *moduleName,
                    const char *callerName, const char *calleeName,
                    const char *description) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    module.setDataLayout("e-p:64:64");
    attachX64StackTestAbi(module);
    EpilogueOffsetTailCallFixture fixture = createEpilogueOffsetTailCallCaller(
        module, mode, callerName, calleeName);

    notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
    localSsaOptions.RunStandardSimplification = false;
    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
    notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
        notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
    if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }

    auto expectWith = [](bool condition, const std::string &message) {
      return expect(condition, message.c_str());
    };
    bool ok = expectWith(
        summary.RemainingBoundaryNodes == 0,
        std::string(description) + " left boundary nodes");
    ok &= expectWith(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) != nullptr,
        std::string(description) + " erased the [RSP.entry+8] store");
    llvm::Function *caller = module.getFunction(callerName);
    ok &= expectWith(caller != nullptr,
                     std::string(description) + " caller is missing");
    if (caller != nullptr) {
      const llvm::CallBase *call = findCallTo(*caller, calleeName);
      ok &= expectWith(
          call != nullptr && call->arg_size() == 1,
          std::string(description) + " tail call lost its stack argument");
      if (call != nullptr) {
        const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
        ok &= expectWith(callInst != nullptr && callInst->isTailCall(),
                         std::string(description) + " tail call lost marker");
      }
    }
    return ok && verifyOk(module, (std::string(description) +
                                   " failed module verifier")
                                      .c_str());
  };
  bool ok = runCase(EpilogueOffsetTailCallMode::BranchConditionEscape,
                    "interface-tail-call-epilogue-offset-branch",
                    "epilogue_branch_caller", "epilogue_branch_callee",
                    "epilogue-offset branch condition escape");
  ok &= runCase(EpilogueOffsetTailCallMode::MemoryStoreEscape,
                "interface-tail-call-epilogue-offset-memory",
                "epilogue_memory_caller", "epilogue_memory_callee",
                "epilogue-offset memory store escape");
  return ok;
}

enum class RspSummaryPhiTailCallMode {
  UniformOffset,
  DivergentOffset,
};

struct RspSummaryPhiTailCallFixture {
  llvm::Function *Caller = nullptr;
  llvm::WeakTrackingVH Store;
};

// 复刻 FUN_47a2a0 的非叶尾调用形态：两分支分别计算 RSP.entry - 136（或
// 负例中的 -128），合流块读取 @RSP 形成带 !notdec.register.summary_ssa.phi
// name="RSP" 的 %RSP.range_summary_ssa PHI；随后经 add PHI,144 写
// [RSP.entry+8] 尾调用栈实参，经 add PHI,88 计算 EntryStackPointer - 48
// 的尾声死标志（lshr 63 / icmp eq 0 / trunc i8 + ctpop.i8），恢复 RSP 到
// 入口值后尾调用 callee（读取 stack+8）并跳 common.ret 返回。
RspSummaryPhiTailCallFixture createRspSummaryPhiTailCallCaller(
    llvm::Module &module, RspSummaryPhiTailCallMode mode,
    const char *callerName, const char *calleeName) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(callerName) + ".sink").str());
  auto *sideEffect = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(callerName) + ".side_effect").str());

  llvm::Function *callee =
      createTailCallStackCallee(module, rsp, sink, calleeName);
  {
    llvm::IRBuilder<> flagClobber(callee->getEntryBlock().getTerminator());
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), sf);
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), zf);
    flagClobber.CreateStore(llvm::ConstantInt::get(i8Type, 0), pf);
  }

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *branchA =
      llvm::BasicBlock::Create(context, "bb1", caller);
  llvm::BasicBlock *branchB =
      llvm::BasicBlock::Create(context, "bb2", caller);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", caller);
  llvm::BasicBlock *commonRet =
      llvm::BasicBlock::Create(context, "common.ret", caller);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspEntry = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *condRaw = loadRegister(builder, rdi, "RDI", "cond.raw");
  llvm::Value *cond = builder.CreateICmpEQ(
      condRaw, llvm::ConstantInt::get(i64Type, 0), "cond");
  builder.CreateCondBr(cond, branchA, branchB);

  builder.SetInsertPoint(branchA);
  llvm::Value *sp1 = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::getSigned(i64Type, -136), "sp1");
  storeRegister(builder, rsp, sp1, "RSP");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), sideEffect);
  builder.CreateBr(merge);

  builder.SetInsertPoint(branchB);
  const int64_t secondOffset =
      mode == RspSummaryPhiTailCallMode::UniformOffset ? -136 : -128;
  llvm::Value *sp2 = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::getSigned(i64Type, secondOffset), "sp2");
  storeRegister(builder, rsp, sp2, "RSP");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 2), sideEffect);
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *mergedRsp =
      loadRegister(builder, rsp, "RSP", "RSP.merge");
  llvm::Value *argAddress = builder.CreateAdd(
      mergedRsp, llvm::ConstantInt::get(i64Type, 144),
      "outgoing.stack8.address");
  llvm::Value *argPointer = builder.CreateIntToPtr(
      argAddress, ptrType, "outgoing.stack8.ptr");
  llvm::StoreInst *stackStore = builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), argPointer);

  llvm::Value *flagBase = builder.CreateAdd(
      mergedRsp, llvm::ConstantInt::get(i64Type, 88),
      "epilogue.offset48");
  llvm::Value *sfValue = builder.CreateTrunc(
      builder.CreateLShr(flagBase, llvm::ConstantInt::get(i64Type, 63),
                         "epilogue.sf.lshr"),
      i8Type, "epilogue.sf");
  storeRegister(builder, sf, sfValue, "SF", 1);
  llvm::Value *zfValue = builder.CreateZExt(
      builder.CreateICmpEQ(flagBase, llvm::ConstantInt::get(i64Type, 0),
                           "epilogue.zf.cmp"),
      i8Type, "epilogue.zf");
  storeRegister(builder, zf, zfValue, "ZF", 1);
  llvm::Value *pfTrunc = builder.CreateTrunc(
      flagBase, i8Type, "epilogue.pf.trunc");
  llvm::Function *ctpop = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::ctpop, {i8Type});
  llvm::Value *pfPop =
      builder.CreateCall(ctpop, {pfTrunc}, "epilogue.pf.pop");
  llvm::Value *pfAnd = builder.CreateAnd(
      pfPop, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf.and");
  llvm::Value *pfValue = builder.CreateXor(
      pfAnd, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf");
  storeRegister(builder, pf, pfValue, "PF", 1);

  // 尾声恢复 RSP 到入口值：尾调用（jmp）时 callee 的 [RSP+8] 正是写出
  // 的 [RSP.entry+8]。
  llvm::Value *callSp = builder.CreateAdd(
      mergedRsp, llvm::ConstantInt::get(i64Type, 136), "rsp.restore");
  storeRegister(builder, rsp, callSp, "RSP");
  llvm::CallInst *tail = builder.CreateCall(callee);
  tail->setTailCall(true);
  builder.CreateBr(commonRet);

  builder.SetInsertPoint(commonRet);
  builder.CreateRetVoid();

  RspSummaryPhiTailCallFixture fixture;
  fixture.Caller = caller;
  fixture.Store = llvm::WeakTrackingVH(stackStore);
  return fixture;
}

// 正例：两分支 RSP.entry - 136 在合流点形成 summary-SSA RSP PHI，PHI 两条
// 入边解析到同一个 EntryStackPointer(-136)。尾调用栈实参写入常量必须精确
// 传到 callee 的 stack+8 形参，且被消费的传出栈 store 与 @RSP 读都被清理。
bool testRspSummaryPhiUniformOffsetCleansTailStore() {
  llvm::LLVMContext context;
  llvm::Module module("interface-rsp-summary-phi-uniform", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  RspSummaryPhiTailCallFixture fixture = createRspSummaryPhiTailCallCaller(
      module, RspSummaryPhiTailCallMode::UniformOffset,
      "rsp_summary_phi_caller", "rsp_summary_phi_callee");
  llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  llvm::PHINode *summaryPhi = nullptr;
  if (llvm::Function *localCaller = module.getFunction("rsp_summary_phi_caller")) {
    for (llvm::Instruction &inst : llvm::instructions(*localCaller)) {
      auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
      if (phi == nullptr) {
        continue;
      }
      llvm::MDNode *metadata =
          phi->getMetadata("notdec.register.summary_ssa.phi");
      if (metadata == nullptr) {
        continue;
      }
      for (const llvm::MDOperand &operand : metadata->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
        if (text != nullptr && text->getString() == "name=RSP") {
          summaryPhi = phi;
          break;
        }
      }
    }
  }
  bool ok = expect(summaryPhi != nullptr,
                   "uniform RSP branches did not produce a summary-SSA phi");
  if (summaryPhi != nullptr && rsp != nullptr) {
    notdec::bin2llvm::NativeStackAddressAnalysis analysis(
        *summaryPhi->getFunction(), rsp, "RSP");
    std::optional<notdec::bin2llvm::NativeStackAddress> address =
        analysis.addressForIntegerValue(summaryPhi);
    ok &= expect(address.has_value() &&
                     address->Kind ==
                         notdec::bin2llvm::NativeStackAddressKind::
                             EntryStackPointer &&
                     address->Base == nullptr && address->Offset == -136,
                 "uniform RSP summary phi did not resolve to EntrySP -136");
    llvm::StoreInst *outgoingStore =
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store);
    ok &= expect(outgoingStore != nullptr,
                 "uniform RSP outgoing stack store disappeared");
    if (outgoingStore != nullptr) {
      std::optional<notdec::bin2llvm::NativeStackAddress> storeAddress =
          analysis.addressForPointer(outgoingStore->getPointerOperand());
      ok &= expect(storeAddress.has_value() &&
                       storeAddress->Kind ==
                           notdec::bin2llvm::NativeStackAddressKind::
                               EntryStackPointer &&
                       storeAddress->Base == nullptr &&
                       storeAddress->Offset == 8,
                   "uniform RSP outgoing stack store did not resolve to "
                   "EntrySP +8");
    }
  }
  // 不折叠 summary-SSA PHI，直接把带未折叠 PHI 的模块送入单遍接口重建，
  // 验证 canEraseTailOutgoingStackStore 放行同地址 EntryStackPointer PHI
  // 传播后能直接清理传出栈 store 与 @RSP 读。
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "RSP summary phi uniform case left boundary nodes");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store) ==
                   nullptr,
               "RSP summary phi uniform case kept the outgoing stack store");
  llvm::Function *caller = module.getFunction("rsp_summary_phi_caller");
  ok &= expect(caller != nullptr,
               "RSP summary phi uniform caller is missing");
  if (caller != nullptr) {
    const llvm::CallBase *call =
        findCallTo(*caller, "rsp_summary_phi_callee");
    ok &= expect(call != nullptr && call->arg_size() == 1,
                 "RSP summary phi uniform tail call lost its stack argument");
    if (call != nullptr && call->arg_size() == 1) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "RSP summary phi uniform tail call lost its marker");
      const auto *arg = llvm::dyn_cast<llvm::ConstantInt>(
          call->getArgOperand(0));
      ok &= expect(arg != nullptr &&
                       arg->getBitWidth() == 64 &&
                       arg->getZExtValue() == 0x1122334455667788ULL,
                   "RSP summary phi uniform tail stack argument is wrong");
    }
  }
  ok &= expect(rsp != nullptr && countLoadsOfGlobal(module, rsp) == 0,
               "RSP summary phi uniform case kept a residual %RSP load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after RSP summary phi uniform test");
}

// 负例：两分支偏移不同（-136 与 -128）→ NativeStackAddressAnalysis 绝不
// 归并该 summary-SSA PHI，只能保守回退 RelativeStackPointer，因此解析不出
// EntryStackPointer 的传出栈 store 必须保留。
bool testRspSummaryPhiDivergentOffsetKeepsTailStore() {
  llvm::LLVMContext context;
  llvm::Module module("interface-rsp-summary-phi-divergent", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  RspSummaryPhiTailCallFixture fixture = createRspSummaryPhiTailCallCaller(
      module, RspSummaryPhiTailCallMode::DivergentOffset,
      "rsp_summary_phi_divergent_caller",
      "rsp_summary_phi_divergent_callee");
  llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  llvm::PHINode *summaryPhi = nullptr;
  if (llvm::Function *localCaller =
          module.getFunction("rsp_summary_phi_divergent_caller")) {
    for (llvm::Instruction &inst : llvm::instructions(*localCaller)) {
      auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
      if (phi == nullptr) {
        continue;
      }
      llvm::MDNode *metadata =
          phi->getMetadata("notdec.register.summary_ssa.phi");
      if (metadata == nullptr) {
        continue;
      }
      for (const llvm::MDOperand &operand : metadata->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
        if (text != nullptr && text->getString() == "name=RSP") {
          summaryPhi = phi;
          break;
        }
      }
    }
  }
  bool ok = expect(summaryPhi != nullptr,
                   "divergent RSP branches did not produce a summary-SSA phi");
  if (summaryPhi != nullptr && rsp != nullptr) {
    notdec::bin2llvm::NativeStackAddressAnalysis analysis(
        *summaryPhi->getFunction(), rsp, "RSP");
    std::optional<notdec::bin2llvm::NativeStackAddress> address =
        analysis.addressForIntegerValue(summaryPhi);
    ok &= expect(address.has_value() &&
                     address->Kind ==
                         notdec::bin2llvm::NativeStackAddressKind::
                             RelativeStackPointer &&
                     address->Base == summaryPhi && address->Offset == 0,
                 "divergent RSP summary phi was mistakenly unified");
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "RSP summary phi divergent case left boundary nodes");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store) !=
                   nullptr,
               "divergent RSP summary phi erased the outgoing stack store");
  return ok && verifyOk(
                   module,
                   "module failed verifier after RSP summary phi divergent "
                   "test");
}

enum class EpilogueFlagPhiTailCallMode {
  ExitBoundary,
  BranchCondition,
  CallInBoundary,
  ZextMemoryStore,
};

struct EpilogueFlagPhiTailCallFixture {
  llvm::Function *Caller = nullptr;
  llvm::WeakTrackingVH Store8;
  llvm::WeakTrackingVH Store16;
  llvm::WeakTrackingVH IncomingLoad32;
  llvm::WeakTrackingVH IncomingLoad64;
  llvm::WeakTrackingVH PhiSf;
  std::string CallerName;
  std::string CalleeName;
};

// 复刻 FUN_47a2a0 的更完整尾调用形态：入口读取 i64 [RSP.entry+8] 与
// i32 [RSP.entry+16]；一条分支用 i32/i64 传出 store 覆写两处入口栈槽后
// 尾调用 callee（callee 读取 i32 stack+8 与 i64 stack+16）并汇入
// common.ret；另一条非尾调用分支从 EntryStackPointer - 48 计算
// SF/ZF/PF 8 位标志。ExitBoundary 模式把两分支标志值写入 @SF/@ZF/@PF，
// 让局部 SSA 在 common.ret 形成 i8 PHI 并汇入 notdec.reg.exit.i8；其余
// 负例模式改用显式 i8 PHI，把汇合后的标志值喂给分支条件、call_in 边界或
// zext i64 + 普通内存 store。
EpilogueFlagPhiTailCallFixture createEpilogueFlagPhiTailCallCaller(
    llvm::Module &module, EpilogueFlagPhiTailCallMode mode,
    const char *callerName, const char *calleeName) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *sf = createRegisterGlobal(module, "SF", i8Type, 0, 1);
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(callerName) + ".sink64").str());
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(callerName) + ".sink32").str());

  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, calleeName, module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *calleeRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *ptr8 = builder.CreateIntToPtr(
        builder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 8),
                          "callee.stack8.address"),
        ptrType, "callee.stack8.ptr");
    llvm::Value *value8 =
        builder.CreateLoad(i32Type, ptr8, "callee.stack8.load");
    llvm::Value *ptr16 = builder.CreateIntToPtr(
        builder.CreateAdd(calleeRsp, llvm::ConstantInt::get(i64Type, 16),
                          "callee.stack16.address"),
        ptrType, "callee.stack16.ptr");
    llvm::Value *value16 =
        builder.CreateLoad(i64Type, ptr16, "callee.stack16.load");
    llvm::Value *sum = builder.CreateAdd(
        builder.CreateZExt(value8, i64Type, "callee.stack8.ext"), value16,
        "callee.stack.sum");
    builder.CreateStore(sum, sink64);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *tailBlock =
      llvm::BasicBlock::Create(context, "tail.call", caller);
  llvm::BasicBlock *nonTailBlock =
      llvm::BasicBlock::Create(context, "non_tail", caller);
  llvm::BasicBlock *commonRet =
      llvm::BasicBlock::Create(context, "common.ret", caller);
  llvm::BasicBlock *phiOther = nullptr;
  llvm::BasicBlock *phiMerge = nullptr;
  llvm::BasicBlock *retA = nullptr;
  llvm::BasicBlock *retB = nullptr;
  if (mode != EpilogueFlagPhiTailCallMode::ExitBoundary) {
    phiOther =
        llvm::BasicBlock::Create(context, "non_tail.other", caller);
    phiMerge =
        llvm::BasicBlock::Create(context, "flag.phi.merge", caller);
    if (mode == EpilogueFlagPhiTailCallMode::BranchCondition) {
      retA = llvm::BasicBlock::Create(context, "phi.ret.a", caller);
      retB = llvm::BasicBlock::Create(context, "phi.ret.b", caller);
    }
  }

  llvm::StoreInst *store8 = nullptr;
  llvm::StoreInst *store16 = nullptr;
  llvm::LoadInst *incoming64 = nullptr;
  llvm::LoadInst *incoming32 = nullptr;
  llvm::Value *entryRegister = nullptr;
  llvm::PHINode *phiSf = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *rspEntry = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, rspEntry, "RSP");
    llvm::Value *entryCond = nullptr;
    if (mode == EpilogueFlagPhiTailCallMode::ExitBoundary) {
      llvm::Value *incoming64Ptr = builder.CreateIntToPtr(
          builder.CreateAdd(rspEntry, llvm::ConstantInt::get(i64Type, 8),
                            "incoming.stack8.address"),
          ptrType, "incoming.stack8.ptr");
      incoming64 = builder.CreateLoad(i64Type, incoming64Ptr,
                                      "incoming.stack8.load");
      llvm::Value *incoming32Ptr = builder.CreateIntToPtr(
          builder.CreateAdd(rspEntry, llvm::ConstantInt::get(i64Type, 16),
                            "incoming.stack16.address"),
          ptrType, "incoming.stack16.ptr");
      incoming32 = builder.CreateLoad(i32Type, incoming32Ptr,
                                      "incoming.stack16.load");
      builder.CreateStore(incoming32, sink32);
      entryCond = builder.CreateICmpEQ(
          incoming64, llvm::ConstantInt::get(i64Type, 0), "entry.cond");
    } else {
      llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
      entryRegister = loadRegister(builder, rdi, "RDI", "entry.rdi");
      entryCond = builder.CreateICmpEQ(
          entryRegister, llvm::ConstantInt::get(i64Type, 0), "entry.cond");
    }
    builder.CreateCondBr(entryCond, tailBlock, nonTailBlock);

    builder.SetInsertPoint(tailBlock);
    if (mode == EpilogueFlagPhiTailCallMode::ExitBoundary) {
      storeRegister(builder, sf, llvm::ConstantInt::get(i8Type, 0), "SF", 1);
      storeRegister(builder, zf, llvm::ConstantInt::get(i8Type, 0), "ZF", 1);
      storeRegister(builder, pf, llvm::ConstantInt::get(i8Type, 0), "PF", 1);
    }
    llvm::Value *out16Ptr = builder.CreateIntToPtr(
        builder.CreateAdd(rspEntry, llvm::ConstantInt::get(i64Type, 16),
                          "outgoing.stack16.address"),
        ptrType, "outgoing.stack16.ptr");
    store16 = builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), out16Ptr);
    llvm::Value *out8Ptr = builder.CreateIntToPtr(
        builder.CreateAdd(rspEntry, llvm::ConstantInt::get(i64Type, 8),
                          "outgoing.stack8.address"),
        ptrType, "outgoing.stack8.ptr");
    store8 = builder.CreateStore(
        llvm::ConstantInt::get(i32Type, 0x12345678), out8Ptr);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateBr(commonRet);

    auto buildFlags = [&](llvm::IRBuilder<> &flagBuilder,
                          llvm::Value *&sfVal, llvm::Value *&zfVal,
                          llvm::Value *&pfVal) {
      llvm::Value *offset48 = flagBuilder.CreateAdd(
          rspEntry, llvm::ConstantInt::getSigned(i64Type, -48),
          "epilogue.offset48");
      llvm::Value *sfLshr = flagBuilder.CreateLShr(
          offset48, llvm::ConstantInt::get(i64Type, 63),
          "epilogue.sf.lshr");
      sfVal = flagBuilder.CreateTrunc(sfLshr, i8Type, "epilogue.sf");
      llvm::Value *zfCmp = flagBuilder.CreateICmpEQ(
          offset48, llvm::ConstantInt::get(i64Type, 0), "epilogue.zf.cmp");
      zfVal = flagBuilder.CreateZExt(zfCmp, i8Type, "epilogue.zf");
      llvm::Value *pfTrunc =
          flagBuilder.CreateTrunc(offset48, i8Type, "epilogue.pf.trunc");
      llvm::Function *ctpop = llvm::Intrinsic::getOrInsertDeclaration(
          &module, llvm::Intrinsic::ctpop, {i8Type});
      llvm::Value *pfPop =
          flagBuilder.CreateCall(ctpop, {pfTrunc}, "epilogue.pf.pop");
      llvm::Value *pfAnd = flagBuilder.CreateAnd(
          pfPop, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf.and");
      pfVal = flagBuilder.CreateXor(
          pfAnd, llvm::ConstantInt::get(i8Type, 1), "epilogue.pf");
    };

    builder.SetInsertPoint(nonTailBlock);
    llvm::Value *sfVal = nullptr;
    llvm::Value *zfVal = nullptr;
    llvm::Value *pfVal = nullptr;
    buildFlags(builder, sfVal, zfVal, pfVal);
    if (mode == EpilogueFlagPhiTailCallMode::ExitBoundary) {
      storeRegister(builder, sf, sfVal, "SF", 1);
      storeRegister(builder, zf, zfVal, "ZF", 1);
      storeRegister(builder, pf, pfVal, "PF", 1);
      builder.CreateBr(commonRet);
    } else {
      llvm::Value *armCond = builder.CreateICmpEQ(
          entryRegister, llvm::ConstantInt::get(i64Type, 7),
          "non_tail.arm.cond");
      builder.CreateCondBr(armCond, phiOther, phiMerge);
      builder.SetInsertPoint(phiOther);
      builder.CreateBr(phiMerge);
      builder.SetInsertPoint(phiMerge);
      phiSf = builder.CreatePHI(i8Type, 2, "epilogue.phi.sf");
      phiSf->addIncoming(sfVal, nonTailBlock);
      phiSf->addIncoming(llvm::ConstantInt::get(i8Type, 0), phiOther);
      llvm::PHINode *phiZf =
          builder.CreatePHI(i8Type, 2, "epilogue.phi.zf");
      phiZf->addIncoming(zfVal, nonTailBlock);
      phiZf->addIncoming(llvm::ConstantInt::get(i8Type, 0), phiOther);
      llvm::PHINode *phiPf =
          builder.CreatePHI(i8Type, 2, "epilogue.phi.pf");
      phiPf->addIncoming(pfVal, nonTailBlock);
      phiPf->addIncoming(llvm::ConstantInt::get(i8Type, 0), phiOther);
      if (mode == EpilogueFlagPhiTailCallMode::BranchCondition) {
        llvm::Value *sfCond = builder.CreateICmpNE(
            phiSf, llvm::ConstantInt::get(i8Type, 0), "phi.sf.cond");
        llvm::Value *zfCond = builder.CreateICmpNE(
            phiZf, llvm::ConstantInt::get(i8Type, 0), "phi.zf.cond");
        llvm::Value *pfCond = builder.CreateICmpNE(
            phiPf, llvm::ConstantInt::get(i8Type, 0), "phi.pf.cond");
        llvm::Value *cond = builder.CreateOr(
            builder.CreateOr(sfCond, zfCond, "phi.cond.sfzf"), pfCond,
            "phi.cond.any");
        builder.CreateCondBr(cond, retA, retB);
        builder.SetInsertPoint(retA);
        builder.CreateRetVoid();
        builder.SetInsertPoint(retB);
        builder.CreateRetVoid();
      } else if (mode == EpilogueFlagPhiTailCallMode::ZextMemoryStore) {
        llvm::Value *sfExt =
            builder.CreateZExt(phiSf, i64Type, "phi.sf.ext");
        llvm::Value *zfExt =
            builder.CreateZExt(phiZf, i64Type, "phi.zf.ext");
        llvm::Value *pfExt =
            builder.CreateZExt(phiPf, i64Type, "phi.pf.ext");
        llvm::Value *combined = builder.CreateOr(
            builder.CreateOr(sfExt, zfExt, "phi.ext.sfzf"), pfExt,
            "phi.ext.any");
        builder.CreateStore(combined, sink64);
        builder.CreateBr(commonRet);
      } else {
        storeRegister(builder, sf, phiSf, "SF", 1);
        storeRegister(builder, zf, phiZf, "ZF", 1);
        storeRegister(builder, pf, phiPf, "PF", 1);
        builder.CreateBr(commonRet);
      }
    }

    builder.SetInsertPoint(commonRet);
    builder.CreateRetVoid();
  }

  EpilogueFlagPhiTailCallFixture fixture;
  fixture.Caller = caller;
  fixture.Store8 = llvm::WeakTrackingVH(store8);
  fixture.Store16 = llvm::WeakTrackingVH(store16);
  fixture.IncomingLoad32 = llvm::WeakTrackingVH(incoming32);
  fixture.IncomingLoad64 = llvm::WeakTrackingVH(incoming64);
  if (phiSf != nullptr) {
    fixture.PhiSf = llvm::WeakTrackingVH(phiSf);
  }
  fixture.CallerName = callerName;
  fixture.CalleeName = calleeName;
  return fixture;
}

// 正例：EntryStackPointer - 48 的 SF/ZF/PF 标志链在 common.ret 汇总到
// i8 PHINode 后流入 notdec.reg.exit.i8(@SF/@ZF/@PF)。traceEpilogueFlagChain
// 必须放行 <=8 位整型 PHINode，才能让两条尾调用传出 store 被清理、入口
// load i32 [RSP.entry+16] 被替换为栈形参，且函数体内不再残留 @RSP 读。
bool testEpilogueFlagPhiInCommonRetAllowsTailStoreCleanup() {
  llvm::LLVMContext context;
  llvm::Module module("interface-tail-flag-phi-exit", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  EpilogueFlagPhiTailCallFixture fixture =
      createEpilogueFlagPhiTailCallCaller(
          module, EpilogueFlagPhiTailCallMode::ExitBoundary,
          "flag_phi_exit_caller", "flag_phi_exit_callee");
  llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
  localSsaOptions.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
  bool sawPhiExit = false;
  if (llvm::Function *localCaller =
          module.getFunction("flag_phi_exit_caller")) {
    for (llvm::BasicBlock &block : *localCaller) {
      if (block.getName() != "common.ret") {
        continue;
      }
      for (llvm::Instruction &inst : block) {
        auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
        if (phi == nullptr || !phi->getType()->isIntegerTy(8)) {
          continue;
        }
        for (llvm::User *user : phi->users()) {
          auto *call = llvm::dyn_cast<llvm::CallInst>(user);
          if (call == nullptr) {
            continue;
          }
          std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
              notdec::bin2llvm::parseNativeRegisterBoundary(*call);
          if (info &&
              info->Kind ==
                  notdec::bin2llvm::NativeRegisterBoundaryKind::Exit &&
              call->arg_size() >= 3 && call->getArgOperand(2) == phi) {
            sawPhiExit = true;
          }
        }
      }
    }
  }
  bool ok = expect(sawPhiExit,
                   "epilogue flag PHI did not feed a notdec.reg.exit.i8 "
                   "boundary in common.ret");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "epilogue flag PHI exit test left boundary nodes");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) ==
                   nullptr,
               "epilogue flag PHI exit test kept the [RSP.entry+8] store");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store16) ==
                   nullptr,
               "epilogue flag PHI exit test kept the [RSP.entry+16] store");
  ok &= expect(
      llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.IncomingLoad32) ==
          nullptr,
      "epilogue flag PHI exit test kept the incoming i32 stack load");
  llvm::Function *caller = module.getFunction("flag_phi_exit_caller");
  ok &= expect(caller != nullptr,
               "epilogue flag PHI exit test caller is missing");
  if (caller != nullptr) {
    bool sawI32StackParam = false;
    bool sawI64StackParam = false;
    for (llvm::Argument &arg : caller->args()) {
      if (arg.getType()->isIntegerTy(32) &&
          arg.getName() == "stack+16.arg") {
        sawI32StackParam = true;
      } else if (arg.getType()->isIntegerTy(64) &&
                 arg.getName() == "stack+8.arg") {
        sawI64StackParam = true;
      }
    }
    ok &= expect(sawI32StackParam,
                 "incoming i32 [RSP.entry+16] load was not replaced by the "
                 "stack+16 parameter");
    ok &= expect(sawI64StackParam,
                 "incoming i64 [RSP.entry+8] load was not replaced by the "
                 "stack+8 parameter");
    const llvm::CallBase *call =
        findCallTo(*caller, "flag_phi_exit_callee");
    ok &= expect(call != nullptr && call->arg_size() == 2,
                 "epilogue flag PHI exit test tail call lost its two stack "
                 "arguments");
    if (call != nullptr && call->arg_size() == 2) {
      const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      ok &= expect(callInst != nullptr && callInst->isTailCall(),
                   "epilogue flag PHI exit test tail call lost its marker");
      const auto *arg8 =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
      const auto *arg16 =
          llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
      ok &= expect(arg8 != nullptr && arg8->getBitWidth() == 32 &&
                       arg8->getZExtValue() == 0x12345678ULL,
                   "epilogue flag PHI exit test lost the i32 stack+8 arg");
      ok &= expect(arg16 != nullptr && arg16->getBitWidth() == 64 &&
                       arg16->getZExtValue() == 0x1122334455667788ULL,
                   "epilogue flag PHI exit test lost the i64 stack+16 arg");
    }
  }
  ok &= expect(rsp != nullptr && countLoadsOfGlobal(module, rsp) == 0,
               "epilogue flag PHI exit test kept a residual @RSP load");
  return ok && verifyOk(
                   module,
                   "module failed verifier after epilogue flag PHI exit test");
}

// 负例：同样的 i8 PHINode 标志汇合链，但 PHI 流向条件分支
//（icmp ne i8 %phi, 0 -> br）、notdec.reg.call_in.i8 边界，或 zext i64
// 后写入普通内存。即使 PHI 本身允许透传，这些终结 sink 仍必须让
// traceEpilogueFlagChain 返回 false 并保守保留尾调用传出 store。
bool testEpilogueFlagPhiFeedingBranchOrRetKeepsTailStore() {
  auto runCase = [](EpilogueFlagPhiTailCallMode mode, const char *moduleName,
                    const char *callerName, const char *calleeName,
                    const char *description) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    module.setDataLayout("e-p:64:64");
    attachX64StackTestAbi(module);
    EpilogueFlagPhiTailCallFixture fixture =
        createEpilogueFlagPhiTailCallCaller(module, mode, callerName,
                                            calleeName);
    notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
    localSsaOptions.RunStandardSimplification = false;
    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
    auto expectWith = [](bool condition, const std::string &message) {
      return expect(condition, message.c_str());
    };
    bool ok = true;
    if (mode == EpilogueFlagPhiTailCallMode::CallInBoundary) {
      llvm::Function *caller = module.getFunction(callerName);
      llvm::PHINode *phi =
          llvm::dyn_cast_or_null<llvm::PHINode>(fixture.PhiSf);
      if (phi == nullptr && caller != nullptr) {
        for (llvm::Instruction &inst : llvm::instructions(*caller)) {
          auto *candidate = llvm::dyn_cast<llvm::PHINode>(&inst);
          if (candidate != nullptr &&
              candidate->getName() == "epilogue.phi.sf") {
            phi = candidate;
            break;
          }
        }
      }
      llvm::GlobalVariable *sf = module.getGlobalVariable("SF");
      llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
      bool inserted = false;
      if (phi != nullptr && sf != nullptr && phi->getParent() != nullptr &&
          phi->getParent()->getTerminator() != nullptr) {
        llvm::IRBuilder<> builder(phi->getParent()->getTerminator());
        (void)notdec::bin2llvm::createNativeRegisterBoundary(
            builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, sf,
            i8Type, 8, 0, phi, "SF.phi.call_in", /*callsiteId=*/0);
        inserted = true;
      }
      ok &= expectWith(inserted,
                       std::string(description) +
                           " did not insert its call_in.i8 boundary");
    }
    notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
        notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
    if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    ok &= expectWith(summary.RemainingBoundaryNodes == 0,
                     std::string(description) + " left boundary nodes");
    ok &= expectWith(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8) != nullptr,
        std::string(description) + " erased the [RSP.entry+8] store");
    ok &= expectWith(
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store16) != nullptr,
        std::string(description) + " erased the [RSP.entry+16] store");
    llvm::Function *caller = module.getFunction(callerName);
    ok &= expectWith(caller != nullptr,
                     std::string(description) + " caller is missing");
    if (caller != nullptr) {
      const llvm::CallBase *call = findCallTo(*caller, calleeName);
      ok &= expectWith(call != nullptr && call->arg_size() == 2,
                       std::string(description) +
                           " tail call lost its two stack arguments");
      if (call != nullptr) {
        const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
        ok &= expectWith(callInst != nullptr && callInst->isTailCall(),
                         std::string(description) +
                             " tail call lost its marker");
      }
    }
    return ok && verifyOk(module, (std::string(description) +
                                   " failed module verifier")
                                      .c_str());
  };
  bool ok = runCase(EpilogueFlagPhiTailCallMode::BranchCondition,
                    "interface-tail-flag-phi-branch",
                    "flag_phi_branch_caller", "flag_phi_branch_callee",
                    "epilogue flag PHI feeding branch condition");
  ok &= runCase(EpilogueFlagPhiTailCallMode::CallInBoundary,
                "interface-tail-flag-phi-call-in",
                "flag_phi_call_in_caller", "flag_phi_call_in_callee",
                "epilogue flag PHI feeding call_in.i8");
  ok &= runCase(EpilogueFlagPhiTailCallMode::ZextMemoryStore,
                "interface-tail-flag-phi-zext-mem",
                "flag_phi_zext_caller", "flag_phi_zext_callee",
                "epilogue flag PHI feeding zext i64 + memory store");
  return ok;
}

struct TailStoreDeepFrameReloadFixture {
  llvm::Function *Caller = nullptr;
  llvm::WeakTrackingVH Store8;
  llvm::WeakTrackingVH FrameLoad;
};

// 构造尾调用传出 [RSP.entry+8] store 后、尾调用前从本地 native 帧固定偏移
// 32 reload i64 的函数；reload 指针经 ptrtoint -> >70 层 add 链 -> inttoptr
// 推导，crossAddressSpace=true 时链中夹带 AS0->AS1->AS0 的 addrspacecast。
TailStoreDeepFrameReloadFixture createTailStoreDeepFrameReloadCaller(
    llvm::Module &module, bool crossAddressSpace, bool unrelatedAddressSpace,
    const char *callerName, const char *calleeName) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *voidType = llvm::Type::getVoidTy(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      (llvm::Twine(callerName) + ".sink").str());
  llvm::Function *callee =
      createTailCallStackCallee(module, rsp, sink, calleeName);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *commonRet =
      llvm::BasicBlock::Create(context, "common.ret", caller);
  llvm::StoreInst *store8 = nullptr;
  llvm::LoadInst *frameLoad = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *callerRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    storeRegister(builder, rsp, callerRsp, "RSP");
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    llvm::FunctionCallee keep = module.getOrInsertFunction(
        (llvm::Twine(callerName) + ".keep").str(),
        llvm::FunctionType::get(voidType, {ptrType}, false));
    builder.CreateCall(keep, {frame});
    if (unrelatedAddressSpace) {
      auto *as1Global = new llvm::GlobalVariable(
          module, i64Type, false, llvm::GlobalValue::InternalLinkage,
          llvm::ConstantInt::get(i64Type, 0),
          (llvm::Twine(callerName) + ".unrelated.as1.global").str(), nullptr,
          llvm::GlobalVariable::NotThreadLocal, /*AddressSpace=*/1);
      llvm::AllocaInst *as1Alloca = builder.CreateAlloca(
          i64Type, /*AddrSpace=*/1, nullptr, "unrelated.as1.alloca");
      llvm::Value *as1Loaded = builder.CreateLoad(
          i64Type, as1Global, "unrelated.as1.load");
      builder.CreateStore(as1Loaded, as1Alloca);
    }
    llvm::Value *outPtr = builder.CreateIntToPtr(
        builder.CreateAdd(callerRsp, llvm::ConstantInt::get(i64Type, 8),
                          "outgoing.stack8.address"),
        ptrType, "outgoing.stack8.ptr");
    store8 = builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), outPtr);
    llvm::Value *slot = builder.CreateGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 32),
        "callee.saved.slot");
    llvm::Value *slotPtr = slot;
    if (crossAddressSpace) {
      llvm::Type *ptr1Type = llvm::PointerType::get(context, 1);
      llvm::Value *as1Slot = builder.CreateAddrSpaceCast(
          slot, ptr1Type, "callee.saved.as1.slot");
      slotPtr = builder.CreateAddrSpaceCast(
          as1Slot, ptrType, "callee.saved.as0.slot");
    }
    llvm::Value *index = builder.CreatePtrToInt(
        slotPtr, i64Type, "callee.saved.int");
    for (unsigned index_i = 0; index_i < 80; ++index_i) {
      index = builder.CreateAdd(
          index, llvm::ConstantInt::get(i64Type, 0),
          "deep.frame.chain");
    }
    llvm::Value *reloadPtr = builder.CreateIntToPtr(
        index, ptrType, "callee.saved.ptr");
    frameLoad =
        builder.CreateLoad(i64Type, reloadPtr, "callee.saved.load");
    storeRegister(builder, rax, frameLoad, "RAX");
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateBr(commonRet);
  }
  {
    llvm::IRBuilder<> builder(commonRet);
    builder.CreateRetVoid();
  }

  TailStoreDeepFrameReloadFixture fixture;
  fixture.Caller = caller;
  fixture.Store8 = llvm::WeakTrackingVH(store8);
  fixture.FrameLoad = llvm::WeakTrackingVH(frameLoad);
  return fixture;
}

// 正/负例：单地址空间函数的 >70 层 AS0 算术链驱动本地帧 reload 时，
// functionUsesOnlyAddressSpace 放行并清理尾调用传出 store；链中夹带
// addrspacecast 到 AS1 的多地址空间 reload 则必须保守保留 store。
bool testTailStoreLocalReloadSingleVsMultiAddressSpace() {
  auto runCase = [](bool crossAddressSpace, bool unrelatedAddressSpace,
                    const char *moduleName, const char *callerName,
                    const char *calleeName, bool expectErased,
                    const char *description) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    module.setDataLayout(crossAddressSpace || unrelatedAddressSpace
                             ? "e-p:64:64-p1:64:64"
                             : "e-p:64:64");
    attachX64StackTestAbi(module);
    TailStoreDeepFrameReloadFixture fixture =
        createTailStoreDeepFrameReloadCaller(
            module, crossAddressSpace, unrelatedAddressSpace, callerName,
            calleeName);
    llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
    bool ok = true;
    if (unrelatedAddressSpace) {
      ok &= expect(
          !notdec::bin2llvm::functionUsesOnlyAddressSpace(*fixture.Caller, 0),
          "unrelated AS1 positive case did not create a multi-AS function");
    }
    notdec::bin2llvm::NativeLocalRegisterSSAOptions localSsaOptions;
    localSsaOptions.RunStandardSimplification = false;
    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localSsaOptions);
    if (unrelatedAddressSpace) {
      ok &= expect(
          !notdec::bin2llvm::functionUsesOnlyAddressSpace(*fixture.Caller, 0),
          "unrelated AS1 instruction was dropped by LocalRegisterSSA");
    }
    ok &= expect(
        llvm::dyn_cast_or_null<llvm::LoadInst>(fixture.FrameLoad) != nullptr,
        (std::string(description) +
         " lost its local-frame reload after LocalRegisterSSA")
            .c_str());
    notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
        notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
    if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    auto expectWith = [](bool condition, const std::string &message) {
      return expect(condition, message.c_str());
    };
    ok &= expectWith(summary.RemainingBoundaryNodes == 0,
                     std::string(description) + " left boundary nodes");
    llvm::StoreInst *remainingStore =
        llvm::dyn_cast_or_null<llvm::StoreInst>(fixture.Store8);
    if (expectErased) {
      ok &= expectWith(remainingStore == nullptr,
                       std::string(description) +
                           " kept the tail-call outgoing stack store");
    } else {
      ok &= expectWith(remainingStore != nullptr,
                       std::string(description) +
                           " erased the tail-call outgoing stack store");
    }
    llvm::Function *caller = module.getFunction(callerName);
    ok &= expectWith(caller != nullptr,
                     std::string(description) + " caller is missing");
    if (caller != nullptr) {
      const llvm::CallBase *call = findCallTo(*caller, calleeName);
      ok &= expectWith(call != nullptr && call->arg_size() == 1,
                       std::string(description) +
                           " tail call lost its stack argument");
      if (call != nullptr) {
        const auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
        ok &= expectWith(callInst != nullptr && callInst->isTailCall(),
                         std::string(description) +
                             " tail call lost its marker");
      }
    }
    if (expectErased) {
      ok &= expectWith(rsp != nullptr && countLoadsOfGlobal(module, rsp) == 0,
                       std::string(description) +
                           " kept a residual @RSP load");
    }
    return ok && verifyOk(module, (std::string(description) +
                                   " failed module verifier")
                                      .c_str());
  };
  bool ok = runCase(/*crossAddressSpace=*/false,
                    /*unrelatedAddressSpace=*/false,
                    "interface-tail-store-deep-frame-single-as",
                    "deep_frame_single_as_caller",
                    "deep_frame_single_as_callee",
                    /*expectErased=*/true,
                    "single-AS deep arithmetic local-frame reload");
  ok &= runCase(/*crossAddressSpace=*/true,
                /*unrelatedAddressSpace=*/false,
                "interface-tail-store-deep-frame-multi-as",
                "deep_frame_multi_as_caller",
                "deep_frame_multi_as_callee",
                /*expectErased=*/false,
                "cross-AS addrspacecast local-frame reload");
  ok &= runCase(/*crossAddressSpace=*/false,
                /*unrelatedAddressSpace=*/true,
                "interface-tail-store-deep-frame-unrelated-as1",
                "deep_frame_unrelated_as1_caller",
                "deep_frame_unrelated_as1_callee",
                /*expectErased=*/true,
                "unrelated AS1 global/alloca with AS0 deep arithmetic "
                "local-frame reload");
  return ok;
}

// valueExpressionStaysInAddressSpace 必须遍历 GEP 的全部下标：非恒定下标中
// 夹带 ptrtoint(addrspacecast ...) 时返回 false；同 AS 的普通 GEP 下标返回
// true。
bool testValueExpressionGepIndexAddressSpace() {
  llvm::LLVMContext context;
  llvm::Module module("native-frame-gep-index-address-space", context);
  module.setDataLayout("e-p:64:64-p1:64:64");
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8ArrayType = llvm::ArrayType::get(i8Type, 16);
  llvm::PointerType *ptr0 = llvm::PointerType::get(context, 0);
  auto *baseAs0 = new llvm::GlobalVariable(
      module, i8ArrayType, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantAggregateZero::get(i8ArrayType), "gep.index.base.as0");
  auto *baseAs1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i8Type, 0), "gep.index.base.as1", nullptr,
      llvm::GlobalVariable::NotThreadLocal, /*AddressSpace=*/1);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "gep_index_address_space", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *as1ToAs0 =
      builder.CreateAddrSpaceCast(baseAs1, ptr0, "gep.index.as1.cast");
  llvm::Value *badIndex =
      builder.CreatePtrToInt(as1ToAs0, i64Type, "gep.index.bad.ptrtoint");
  llvm::Value *badGep =
      builder.CreateGEP(i8Type, baseAs0, badIndex, "gep.index.bad");
  llvm::Value *goodIndex =
      builder.CreatePtrToInt(baseAs0, i64Type, "gep.index.good.ptrtoint");
  llvm::Value *goodGep =
      builder.CreateGEP(i8Type, baseAs0, goodIndex, "gep.index.good");
  builder.CreateRetVoid();

  llvm::Constant *constBadIndex = llvm::ConstantExpr::getPtrToInt(
      llvm::ConstantExpr::getAddrSpaceCast(baseAs1, ptr0), i64Type);
  llvm::Constant *constBadGep = llvm::ConstantExpr::getGetElementPtr(
      i8Type, baseAs0, constBadIndex);
  llvm::Constant *constGoodIndex =
      llvm::ConstantExpr::getPtrToInt(baseAs0, i64Type);
  llvm::Constant *constGoodGep = llvm::ConstantExpr::getGetElementPtr(
      i8Type, baseAs0, constGoodIndex);

  bool ok = expect(
      !notdec::bin2llvm::valueExpressionStaysInAddressSpace(badGep, 0),
      "GEP with ptrtoint(addrspacecast) instruction index was accepted");
  ok &= expect(
      !notdec::bin2llvm::valueExpressionStaysInAddressSpace(constBadGep, 0),
      "GEP with ptrtoint(addrspacecast) constant index was accepted");
  ok &= expect(
      notdec::bin2llvm::valueExpressionStaysInAddressSpace(goodGep, 0),
      "single-AS GEP with ptrtoint index was rejected");
  ok &= expect(
      notdec::bin2llvm::valueExpressionStaysInAddressSpace(constGoodGep, 0),
      "single-AS constant GEP with ptrtoint index was rejected");
  return ok && verifyOk(
                   module,
                   "module failed verifier after GEP index address-space test");
}

// 共享只读寄存器全局判定/命名辅助：元数据 name 优先、缺失/空回退全局名、
// 穿透 pointer cast，以及非寄存器全局/非指针/nullptr 返回 false/nullptr。
bool testNativeRegisterGlobalHelpers() {
  llvm::LLVMContext context;
  llvm::Module module("native-register-global-helpers", context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);

  auto *namedMeta = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "raw.register.global");
  {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "space=register"),
        llvm::MDString::get(context, "name=RAX"),
    };
    namedMeta->setMetadata("notdec.register",
                           llvm::MDNode::get(context, fields));
  }
  auto *missingName = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fallback.register.global");
  {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "space=register"),
    };
    missingName->setMetadata("notdec.register",
                             llvm::MDNode::get(context, fields));
  }
  auto *emptyName = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "empty_name.register.global");
  {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "name="),
    };
    emptyName->setMetadata("notdec.register",
                           llvm::MDNode::get(context, fields));
  }
  auto *plainGlobal = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "plain.global");

  llvm::Constant *castValue = llvm::ConstantExpr::getAddrSpaceCast(
      namedMeta, llvm::PointerType::get(context, 1));
  const llvm::Value *constCastValue = castValue;
  llvm::Value *nonConstNamedMeta = namedMeta;
  const llvm::Value *constNamedMeta = namedMeta;
  llvm::Value *intValue = llvm::ConstantInt::get(i64Type, 7);
  const llvm::Value *constIntValue = intValue;

  bool ok =
      expect(notdec::bin2llvm::isNativeRegisterGlobal(*namedMeta),
             "metadata-tagged global was not recognized");
  ok &= expect(notdec::bin2llvm::isNativeRegisterGlobal(*missingName),
               "register global without name field was not recognized");
  ok &= expect(!notdec::bin2llvm::isNativeRegisterGlobal(*plainGlobal),
               "plain global was mistaken for a register global");
  ok &= expect(notdec::bin2llvm::nativeRegisterName(*namedMeta) == "RAX",
               "nativeRegisterName did not prefer metadata name field");
  ok &= expect(
      notdec::bin2llvm::nativeRegisterName(*missingName) ==
          "fallback.register.global",
      "nativeRegisterName did not fall back to global name when name field is "
      "missing");
  ok &= expect(
      notdec::bin2llvm::nativeRegisterName(*emptyName) ==
          "empty_name.register.global",
      "nativeRegisterName did not fall back to global name when name field is "
      "empty");
  ok &= expect(notdec::bin2llvm::nativeRegisterName(*plainGlobal) ==
                   "plain.global",
               "nativeRegisterName did not return the global name for a plain "
               "global");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(
                   nonConstNamedMeta) == namedMeta,
               "nativeRegisterGlobalFromPointer failed on register global");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(
                   constNamedMeta) == namedMeta,
               "const nativeRegisterGlobalFromPointer failed on register "
               "global");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(castValue) ==
                   namedMeta,
               "nativeRegisterGlobalFromPointer did not strip pointer cast");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(
                   constCastValue) == namedMeta,
               "const nativeRegisterGlobalFromPointer did not strip pointer "
               "cast");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(plainGlobal) ==
                   nullptr,
               "plain global pointer was accepted as register global");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(intValue) ==
                   nullptr,
               "non-pointer value was accepted as register global pointer");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(
                   constIntValue) == nullptr,
               "const non-pointer value was accepted as register global "
               "pointer");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(
                   static_cast<llvm::Value *>(nullptr)) == nullptr,
               "null value was accepted as register global pointer");
  ok &= expect(notdec::bin2llvm::nativeRegisterGlobalFromPointer(
                   static_cast<const llvm::Value *>(nullptr)) == nullptr,
               "const null value was accepted as register global pointer");
  return ok;
}

// 正例（复刻 FUN_48d250 / FUN_b2270）：入口块先向本地 native 帧写
// callee-saved，再读 [RSP.entry+8]；后续块有跨槽更宽的 store 覆写同一槽。
// 入口块首个屏障之前的只读 load 必须替换为 stack+8 入口形参，后置 DAE 不得
// 因此删除形参；跨槽 store 保持不动。
bool testUnsafeStackSlotEntryLoadBeforeBarrierReplaced() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unsafe-stack-entry-load", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unsafe_entry_stack_field_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));

  llvm::Function *tailTarget = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "unsafe_entry_stack_tail_target", module);
  llvm::IRBuilder<> tailBuilder(
      llvm::BasicBlock::Create(context, "entry", tailTarget));
  tailBuilder.CreateRetVoid();

  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "unsafe_entry_stack_target",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", target);
  llvm::BasicBlock *next = llvm::BasicBlock::Create(context, "next", target);
  llvm::LoadInst *entryLoad = nullptr;
  llvm::StoreInst *widerStore = nullptr;
  llvm::StoreInst *disjointStore = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *savedSlot = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 16),
        "callee.saved.slot");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL),
                        savedSlot);
    llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *stack24Pointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 24),
                          "stack24.address"),
        ptrType, "stack24.ptr");
    disjointStore = builder.CreateStore(
        llvm::ConstantInt::get(i32Type, 0x55667788), stack24Pointer);
    llvm::Value *stack8Pointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.address"),
        ptrType, "stack8.ptr");
    entryLoad = builder.CreateLoad(i32Type, stack8Pointer, "stack8.load");
    builder.CreateBr(next);

    llvm::IRBuilder<> nextBuilder(next);
    llvm::Value *widened =
        nextBuilder.CreateZExt(entryLoad, i64Type, "stack8.widened");
    widerStore = nextBuilder.CreateStore(widened, stack8Pointer);
    llvm::Value *entryRdi =
        loadRegister(nextBuilder, rdi, "RDI", "RDI.entry");
    llvm::Value *fieldPointer = nextBuilder.CreateIntToPtr(
        nextBuilder.CreateAdd(entryRdi, llvm::ConstantInt::get(i64Type, 68),
                              "rdi.field.address"),
        ptrType, "rdi.field.ptr");
    llvm::Value *field =
        nextBuilder.CreateLoad(i32Type, fieldPointer, "rdi.field.load");
    nextBuilder.CreateStore(field, sink);
    llvm::CallInst *tail = nextBuilder.CreateCall(tailTarget);
    tail->setTailCall(true);
    nextBuilder.CreateRetVoid();
  }

  llvm::Function *wrapper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "unsafe_entry_stack_wrapper", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapper));
    llvm::AllocaInst *callerFrame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {callerFrame});
    llvm::Value *outgoingSlot = builder.CreateInBoundsGEP(
        i8Type, callerFrame, llvm::ConstantInt::get(i64Type, 0),
        "outgoing.stack8.slot");
    builder.CreateStore(llvm::ConstantInt::get(i32Type, 42), outgoingSlot);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1000),
                  "RDI");
    builder.CreateCall(target);
    builder.CreateRetVoid();
  }

  llvm::WeakTrackingVH entryLoadHandle(entryLoad);
  llvm::WeakTrackingVH widerStoreHandle(widerStore);
  llvm::WeakTrackingVH disjointStoreHandle(disjointStore);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "unsafe entry stack load test left boundary nodes");
  target = module.getFunction("unsafe_entry_stack_target");
  ok &= expect(target != nullptr,
               "unsafe entry stack target function is missing");
  const llvm::Argument *stackArg = nullptr;
  if (target != nullptr) {
    for (const llvm::Argument &argument : target->args()) {
      if (argument.getName() == "stack+8.arg") {
        stackArg = &argument;
        break;
      }
    }
    ok &= expect(stackArg != nullptr &&
                     stackArg->getType() == i32Type,
                 "unsafe entry stack target lost i32 stack+8.arg");
    ok &= expect(llvm::dyn_cast_or_null<llvm::LoadInst>(entryLoadHandle) ==
                     nullptr,
                 "entry block pre-barrier stack load was not replaced by the "
                 "incoming stack parameter");
    if (stackArg != nullptr) {
      ok &= expect(!stackArg->use_empty(),
                   "incoming stack+8 parameter became unused after replacement");
    }
  }
  llvm::StoreInst *retainedStore =
      llvm::dyn_cast_or_null<llvm::StoreInst>(widerStoreHandle);
  ok &= expect(retainedStore != nullptr &&
                   retainedStore->getValueOperand()->getType() == i64Type,
               "wider cross-slot stack store was not preserved");
  if (retainedStore != nullptr) {
    auto *widened =
        llvm::dyn_cast<llvm::ZExtInst>(retainedStore->getValueOperand());
    ok &= expect(widened != nullptr && widened->getOperand(0) == stackArg,
                 "wider cross-slot stack store does not consume the incoming "
                 "stack+8 parameter data chain");
  }
  llvm::StoreInst *retainedDisjointStore =
      llvm::dyn_cast_or_null<llvm::StoreInst>(disjointStoreHandle);
  ok &= expect(retainedDisjointStore != nullptr &&
                   retainedDisjointStore->getValueOperand()->getType() ==
                       i32Type,
               "disjoint EntrySP+24 store was not safely skipped and preserved");
  return ok && verifyOk(
                   module,
                   "module failed verifier after unsafe entry stack load test");
}

// 负例 1（入口块屏障之后不替换）：入口块先执行未知 RAM 写，之后的
// [RSP.entry+8] load 位于首个内存屏障之后；后续块仍有跨槽更宽 store，
// 该 load 不得被替换。
bool testUnsafeStackSlotLoadAfterEntryBarrierNotReplaced() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unsafe-stack-entry-barrier", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "entry_barrier_stack_sink");

  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "entry_barrier_stack_target", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", target);
  llvm::BasicBlock *next = llvm::BasicBlock::Create(context, "next", target);
  llvm::LoadInst *entryLoad = nullptr;
  llvm::StoreInst *widerStore = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *entryRdi = loadRegister(builder, rdi, "RDI", "RDI.entry");
    llvm::Value *ramPointer =
        builder.CreateIntToPtr(entryRdi, ptrType, "barrier.ram.ptr");
    llvm::Value *storedValue = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 1), "barrier.ram.value");
    builder.CreateStore(storedValue, ramPointer);
    llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *stack8Pointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.address"),
        ptrType, "stack8.ptr");
    entryLoad = builder.CreateLoad(i32Type, stack8Pointer, "stack8.load");
    builder.CreateStore(entryLoad, sink);
    builder.CreateBr(next);

    llvm::IRBuilder<> nextBuilder(next);
    widerStore = nextBuilder.CreateStore(storedValue, stack8Pointer);
    nextBuilder.CreateRetVoid();
  }

  llvm::WeakTrackingVH entryLoadHandle(entryLoad);
  llvm::WeakTrackingVH widerStoreHandle(widerStore);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  auto *retainedLoad =
      llvm::dyn_cast_or_null<llvm::LoadInst>(entryLoadHandle);
  ok &= expect(retainedLoad != nullptr && retainedLoad->getType() == i32Type,
               "stack load after an entry-block barrier was wrongly replaced");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(widerStoreHandle) !=
                   nullptr,
               "wider cross-slot store was dropped in entry barrier test");
  return ok && verifyOk(
                   module,
                   "module failed verifier after entry barrier stack load test");
}

// 负例 2（入口块内同槽提前覆写不替换）：入口块先以同槽宽 i32 store 覆写
// [RSP.entry+8]，随后再 load i32；后续块中用更宽 i64 store 触发 unsafe
// 分支，入口块内的同槽写必须作为 firstBarrier 拦住其后的 load。
bool testUnsafeStackSlotLoadAfterSameBlockOverwriteNotReplaced() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unsafe-stack-same-block-overwrite", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "same_block_stack_sink");

  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "same_block_stack_target", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", target);
  llvm::BasicBlock *next = llvm::BasicBlock::Create(context, "next", target);
  llvm::LoadInst *entryLoad = nullptr;
  llvm::StoreInst *overwritingStore = nullptr;
  llvm::StoreInst *widerStore = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *stack8Pointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.address"),
        ptrType, "stack8.ptr");
    llvm::Value *entryRdi = loadRegister(builder, rdi, "RDI", "RDI.entry");
    llvm::Value *storedValue = builder.CreateTrunc(
        entryRdi, i32Type, "overwrite.value");
    overwritingStore = builder.CreateStore(storedValue, stack8Pointer);
    // 用独立指针表达式读取同一 [RSP.entry+8] 槽，避免后置 InstCombine 把
    // 同宽 store->load 前向掉，确保断言观察的是接口重建是否替换了该 load。
    llvm::Value *stack8LoadPointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.load.address"),
        ptrType, "stack8.load.ptr");
    entryLoad =
        builder.CreateLoad(i32Type, stack8LoadPointer, "stack8.load");
    builder.CreateStore(entryLoad, sink);
    builder.CreateBr(next);

    llvm::IRBuilder<> nextBuilder(next);
    llvm::Value *widened =
        nextBuilder.CreateZExt(entryLoad, i64Type, "stack8.widened");
    widerStore = nextBuilder.CreateStore(widened, stack8Pointer);
    nextBuilder.CreateRetVoid();
  }

  llvm::WeakTrackingVH entryLoadHandle(entryLoad);
  llvm::WeakTrackingVH overwritingStoreHandle(overwritingStore);
  llvm::WeakTrackingVH widerStoreHandle(widerStore);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  auto *retainedLoad =
      llvm::dyn_cast_or_null<llvm::LoadInst>(entryLoadHandle);
  ok &= expect(retainedLoad != nullptr && retainedLoad->getType() == i32Type,
               "stack load after an earlier same-slot entry store was wrongly "
               "replaced");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(
                   overwritingStoreHandle) != nullptr,
               "overwriting entry stack store was dropped");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(widerStoreHandle) !=
                   nullptr,
               "wider cross-slot store was dropped in same-block overwrite "
               "test");
  return ok && verifyOk(
                   module,
                   "module failed verifier after same-block overwrite test");
}

// 负例 3a（入口块先写 notdec_stack.shadow 不替换）：shadow alloca 代表
// 入口栈侧别名区域，绝不能当作与入口栈形参不相交的本地局部对象；写
// shadow 后再 load [RSP.entry+8] 必须被 firstBarrier 拦住。
bool testUnsafeStackSlotLoadAfterShadowStoreNotReplaced() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unsafe-stack-shadow-store", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "shadow_store_stack_sink");
  auto *shadowEscape = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "shadow_store_stack_escape");

  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "shadow_store_stack_target", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", target);
  llvm::BasicBlock *next = llvm::BasicBlock::Create(context, "next", target);
  llvm::LoadInst *entryLoad = nullptr;
  llvm::StoreInst *shadowStore = nullptr;
  llvm::StoreInst *widerStore = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *shadow = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.shadow");
    shadow->setAlignment(llvm::Align(8));
    llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *stack8Pointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.address"),
        ptrType, "stack8.ptr");
    shadowStore = builder.CreateStore(
        llvm::ConstantInt::get(i32Type, 0x11223344), shadow);
    entryLoad = builder.CreateLoad(i32Type, stack8Pointer, "stack8.load");
    builder.CreateStore(entryLoad, sink);
    builder.CreateBr(next);

    llvm::IRBuilder<> nextBuilder(next);
    nextBuilder.CreateStore(shadow, shadowEscape);
    llvm::Value *widened =
        nextBuilder.CreateZExt(entryLoad, i64Type, "stack8.widened");
    widerStore = nextBuilder.CreateStore(widened, stack8Pointer);
    nextBuilder.CreateRetVoid();
  }

  llvm::WeakTrackingVH entryLoadHandle(entryLoad);
  llvm::WeakTrackingVH shadowStoreHandle(shadowStore);
  llvm::WeakTrackingVH widerStoreHandle(widerStore);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  auto *retainedLoad =
      llvm::dyn_cast_or_null<llvm::LoadInst>(entryLoadHandle);
  ok &= expect(retainedLoad != nullptr && retainedLoad->getType() == i32Type,
               "stack load after an entry shadow-alloca store was wrongly "
               "replaced");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(shadowStoreHandle) !=
                   nullptr,
               "entry notdec_stack.shadow store was dropped");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(widerStoreHandle) !=
                   nullptr,
               "wider cross-slot store was dropped in shadow store test");
  return ok && verifyOk(
                   module,
                   "module failed verifier after entry shadow store test");
}

// 负例 3b（入口块先写越界 notdec_stack.native 偏移不替换）：对本地 native
// 帧 alloca 的越界 store 不属于可安全跳过的本地对象写，必须作为屏障。
bool testUnsafeStackSlotLoadAfterOutOfBoundsNativeStoreNotReplaced() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unsafe-stack-oob-native-store", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "oob_native_store_stack_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType}, false));

  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "oob_native_store_stack_target", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", target);
  llvm::BasicBlock *next = llvm::BasicBlock::Create(context, "next", target);
  llvm::LoadInst *entryLoad = nullptr;
  llvm::StoreInst *widerStore = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *oobSlot = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 64),
        "oob.native.slot");
    llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *stack8Pointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.address"),
        ptrType, "stack8.ptr");
    builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), oobSlot);
    entryLoad = builder.CreateLoad(i32Type, stack8Pointer, "stack8.load");
    builder.CreateStore(entryLoad, sink);
    builder.CreateBr(next);

    llvm::IRBuilder<> nextBuilder(next);
    llvm::Value *widened =
        nextBuilder.CreateZExt(entryLoad, i64Type, "stack8.widened");
    widerStore = nextBuilder.CreateStore(widened, stack8Pointer);
    nextBuilder.CreateRetVoid();
  }

  llvm::WeakTrackingVH entryLoadHandle(entryLoad);
  llvm::WeakTrackingVH widerStoreHandle(widerStore);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  auto *retainedLoad =
      llvm::dyn_cast_or_null<llvm::LoadInst>(entryLoadHandle);
  ok &= expect(retainedLoad != nullptr && retainedLoad->getType() == i32Type,
               "stack load after an out-of-bounds native frame store was "
               "wrongly replaced");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(widerStoreHandle) !=
                   nullptr,
               "wider cross-slot store was dropped in out-of-bounds native "
               "store test");
  return ok && verifyOk(
                   module,
                   "module failed verifier after out-of-bounds native store "
                   "test");
}

// 负例 4（入口块先调用 notdec.register.userop.* 不替换）：userop 不是已知
// 无 RAM 写副作用的辅助调用，不能走 CallBase 白名单，必须作为 firstBarrier。
bool testUnsafeStackSlotLoadAfterUserOpCallNotReplaced() {
  llvm::LLVMContext context;
  llvm::Module module("interface-unsafe-stack-userop-barrier", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "userop_barrier_stack_sink");
  llvm::FunctionCallee userOp = module.getOrInsertFunction(
      "notdec.register.userop.mystery",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false));

  llvm::Function *target = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "userop_barrier_stack_target", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", target);
  llvm::BasicBlock *next = llvm::BasicBlock::Create(context, "next", target);
  llvm::LoadInst *entryLoad = nullptr;
  llvm::StoreInst *widerStore = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(userOp, {});
    llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *stack8Pointer = builder.CreateIntToPtr(
        builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                          "stack8.address"),
        ptrType, "stack8.ptr");
    entryLoad = builder.CreateLoad(i32Type, stack8Pointer, "stack8.load");
    builder.CreateStore(entryLoad, sink);
    builder.CreateBr(next);

    llvm::IRBuilder<> nextBuilder(next);
    llvm::Value *widened =
        nextBuilder.CreateZExt(entryLoad, i64Type, "stack8.widened");
    widerStore = nextBuilder.CreateStore(widened, stack8Pointer);
    nextBuilder.CreateRetVoid();
  }

  llvm::WeakTrackingVH entryLoadHandle(entryLoad);
  llvm::WeakTrackingVH widerStoreHandle(widerStore);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_INTERFACE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  auto *retainedLoad =
      llvm::dyn_cast_or_null<llvm::LoadInst>(entryLoadHandle);
  ok &= expect(retainedLoad != nullptr && retainedLoad->getType() == i32Type,
               "stack load after an entry userop call was wrongly replaced");
  ok &= expect(llvm::dyn_cast_or_null<llvm::StoreInst>(widerStoreHandle) !=
                   nullptr,
               "wider cross-slot store was dropped in userop barrier test");
  return ok && verifyOk(
                   module,
                   "module failed verifier after userop barrier stack load "
                   "test");
}

// 间接调用栈实参槽裁剪测试专用 ABI：RDI 是唯一寄存器输入，栈 pentry 从
// stackOffset 起按 8 字节步进展开，StackShift=8。
void attachIndirectStackArgBytesTestAbi(llvm::Module &module,
                                        uint64_t stackOffset) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_ssa_indirect_stack_arg_bytes_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "RDI";
  abi.Inputs.push_back(input);
  addStackInput(abi, "stack", stackOffset, 8, 32);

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

  for (llvm::StringRef name : {"RBX", "RBP"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name.str();
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

struct IndirectStackArgBytesFixture {
  llvm::Function *Caller = nullptr;
  llvm::GlobalVariable *Rdx = nullptr;
  llvm::GlobalVariable *Rsi = nullptr;
};

std::string indirectInputsMetadataText(const llvm::CallBase *call) {
  if (call == nullptr) {
    return {};
  }
  llvm::MDNode *node = call->getMetadata("notdec.indirect_inputs");
  if (node == nullptr) {
    return {};
  }
  const std::string prefix = "inputs=";
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text != nullptr && text->getString().starts_with(prefix)) {
      return text->getString().drop_front(prefix.size()).str();
    }
  }
  return {};
}

size_t encodedIndirectSlotCount(const std::string &text) {
  if (text.empty()) {
    return 0;
  }
  return 1 + static_cast<size_t>(std::count(text.begin(), text.end(), ';'));
}

// 构造间接调用点：推断槽集合为 RDI + stack+8（有效 8B 实参）+
// stack+16（承载外部调用后 clobbered RDX 的补位槽）。
IndirectStackArgBytesFixture createIndirectStackPadFixture(
    llvm::Module &module, const char *callerName,
    bool stackArgFromEntryRsi = false) {
  llvm::LLVMContext &context = module.getContext();
  attachIndirectStackArgBytesTestAbi(module, 8);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RAX");
  auto *functionPointer = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_stack_arg_bytes_fp");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(voidType, {ptrType}, false));
  llvm::Function *clobber = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::ExternalLinkage,
      "indirect_stack_arg_bytes_clobber", module);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Value *entryRsi = stackArgFromEntryRsi
                              ? loadRegister(builder, rsi, "RSI", "RSI.entry")
                              : nullptr;
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *adjustedRsp = builder.CreateSub(
      entryRsp, llvm::ConstantInt::get(i64Type, 16), "RSP.adjust");
  storeRegister(builder, rsp, adjustedRsp, "RSP");
  builder.CreateCall(clobber);
  llvm::Value *rdxValue =
      loadRegister(builder, rdx, "RDX", "RDX.clobber");
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1111), "RDI");
  llvm::Value *validSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 16),
      "outgoing.stack8.slot");
  builder.CreateStore(
      stackArgFromEntryRsi
          ? entryRsi
          : llvm::ConstantInt::get(i64Type, 0x2222333344445555ULL),
      validSlot);
  llvm::Value *padSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 24),
      "outgoing.stack16.slot");
  builder.CreateStore(rdxValue, padSlot);
  builder.CreateCall(llvm::FunctionType::get(voidType, {}, false),
                     functionPointer, {});
  builder.CreateRetVoid();
  return IndirectStackArgBytesFixture{caller, rdx, rsi};
}

notdec::bin2llvm::NativeCallsiteHint makeIndirectStackArgBytesHint(
    llvm::StringRef callerName, uint64_t stackArgBytes) {
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = callerName.str();
  hint.Block = "entry";
  hint.Indirect = true;
  hint.Occurrence = 0;
  hint.StackArgBytes = stackArgBytes;
  return hint;
}

// 正例 1：stack_arg_bytes=8 裁剪掉 stack+16 的补位槽（承载 clobbered RDX），
// 不残留 RDX 读，同时 stack+8 的 8B 实参完整传入。
bool testIndirectCallsiteStackArgBytesTrimsPadSlotEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-stack-arg-bytes-pad", context);
  module.setDataLayout("e-p:64:64");
  IndirectStackArgBytesFixture fixture = createIndirectStackPadFixture(
      module, "indirect_stack_bytes_pad_caller");
  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_stack_bytes_pad_caller", 8);

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "indirect stack_arg_bytes=8 left boundary nodes");
  llvm::Function *caller =
      module.getFunction("indirect_stack_bytes_pad_caller");
  ok &= expect(caller != nullptr,
               "indirect stack_arg_bytes=8 caller is missing");
  const llvm::CallBase *call =
      caller != nullptr ? findIndirectCall(*caller) : nullptr;
  ok &= expect(call != nullptr, "indirect stack_arg_bytes call is missing");
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "stack_arg_bytes=8 did not trim the stack+16 pad slot");
  if (call != nullptr && call->arg_size() == 2) {
    const auto *registerArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    const auto *stackArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
    ok &= expect(registerArg != nullptr &&
                     registerArg->getZExtValue() == 0x1111ULL,
                 "stack_arg_bytes=8 dropped the RDI register argument");
    ok &= expect(stackArg != nullptr &&
                     stackArg->getZExtValue() == 0x2222333344445555ULL,
                 "stack_arg_bytes=8 did not pass the valid stack+8 argument");
  }
  ok &= expect(caller != nullptr &&
                   !hasRegisterReadInstruction(*caller, fixture.Rdx),
               "trimmed stack+16 pad slot left an RDX read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect stack_arg_bytes=8");
}

// 正例 1b：保留的 stack+8 实参来自 caller 入口 %RSI（不是常量）。M1 修复前
// Phase 2 对间接调用直接返回空栈槽集合，%RSI 入口值不会被观察成形参，调用点
// 也无法把入口参数传进间接调用；被裁掉的 stack+16 补位槽（RDX）不得被观察或
// 残留寄存器读。
bool testIndirectCallsiteStackArgBytesObservesEntryRegisterStackArg() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-stack-arg-bytes-entry-rsi", context);
  module.setDataLayout("e-p:64:64");
  IndirectStackArgBytesFixture fixture = createIndirectStackPadFixture(
      module, "indirect_stack_bytes_entry_rsi_caller",
      /*stackArgFromEntryRsi=*/true);
  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_stack_bytes_entry_rsi_caller", 8);

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);

  llvm::Function *phase1Caller =
      module.getFunction("indirect_stack_bytes_entry_rsi_caller");
  const llvm::CallBase *phase1Call =
      phase1Caller != nullptr ? findIndirectCall(*phase1Caller) : nullptr;
  const std::string phase1Inputs =
      indirectInputsMetadataText(phase1Call);
  bool ok = expect(phase1Call != nullptr,
                   "entry RSI stack_arg_bytes call is missing after Phase 1");
  ok &= expect(phase1Inputs.find("R,RDI,") != std::string::npos &&
                   phase1Inputs.find("S,,stack,8,") != std::string::npos,
               "Phase 1 metadata lost RDI or the valid stack+8 slot");
  ok &= expect(phase1Inputs.find("S,,stack,16,") == std::string::npos,
               "Phase 1 metadata kept the trimmed stack+16 pad slot");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  ok &= expect(demand.IrUnchanged,
               "entry RSI stack_arg_bytes demand analysis modified module");
  bool rsiEntryDemanded = false;
  bool rdxEntryDemanded = false;
  for (const auto &functionFacts : demand.Functions) {
    if (functionFacts.FunctionName !=
        "indirect_stack_bytes_entry_rsi_caller") {
      continue;
    }
    if (auto it = functionFacts.Registers.find("RSI");
        it != functionFacts.Registers.end()) {
      rsiEntryDemanded = !it->second.EntryDemanded.isZero();
    }
    if (auto it = functionFacts.Registers.find("RDX");
        it != functionFacts.Registers.end()) {
      rdxEntryDemanded = !it->second.EntryDemanded.isZero();
    }
  }
  ok &= expect(rsiEntryDemanded,
               "Phase 2 did not observe entry RSI on the valid stack+8 slot");
  ok &= expect(!rdxEntryDemanded,
               "Phase 2 observed RDX through the trimmed stack+16 pad slot");

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "entry RSI stack_arg_bytes left boundary nodes");
  llvm::Function *caller =
      module.getFunction("indirect_stack_bytes_entry_rsi_caller");
  ok &= expect(caller != nullptr && caller->arg_size() == 1 &&
                   caller->getArg(0)->getType()->isIntegerTy(64),
               "caller did not expose the entry RSI stack argument parameter");
  const llvm::CallBase *call =
      caller != nullptr ? findIndirectCall(*caller) : nullptr;
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "entry RSI stack call did not keep RDI and stack+8 arguments");
  if (call != nullptr && call->arg_size() == 2 && caller != nullptr &&
      caller->arg_size() == 1) {
    const auto *registerArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    ok &= expect(registerArg != nullptr &&
                     registerArg->getZExtValue() == 0x1111ULL,
                 "entry RSI stack call dropped the RDI register argument");
    ok &= expect(call->getArgOperand(1) == caller->getArg(0),
                 "entry RSI stack call did not forward the caller parameter");
  }
  ok &= expect(caller != nullptr &&
                   !hasRegisterReadInstruction(*caller, fixture.Rsi) &&
                   !hasRegisterReadInstruction(*caller, fixture.Rdx),
               "entry RSI stack call kept an RSI or RDX register read");
  return ok && verifyOk(
                   module,
                   "module failed verifier after entry RSI stack_arg_bytes");
}

// 正例 2：stack_arg_bytes=0 裁剪全部栈实参槽，寄存器实参槽保留。
bool testIndirectCallsiteStackArgBytesZeroTrimsAllStackSlots() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-stack-arg-bytes-zero", context);
  module.setDataLayout("e-p:64:64");
  (void)createIndirectStackPadFixture(module,
                                      "indirect_stack_bytes_zero_caller");
  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_stack_bytes_zero_caller", 0);

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "indirect stack_arg_bytes=0 left boundary nodes");
  llvm::Function *caller =
      module.getFunction("indirect_stack_bytes_zero_caller");
  ok &= expect(caller != nullptr,
               "indirect stack_arg_bytes=0 caller is missing");
  const llvm::CallBase *call =
      caller != nullptr ? findIndirectCall(*caller) : nullptr;
  ok &= expect(call != nullptr && call->arg_size() == 1,
               "stack_arg_bytes=0 did not trim all stack argument slots");
  if (call != nullptr && call->arg_size() == 1) {
    const auto *registerArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    ok &= expect(registerArg != nullptr &&
                     registerArg->getZExtValue() == 0x1111ULL,
                 "stack_arg_bytes=0 dropped the RDI register argument");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect stack_arg_bytes=0");
}

// 正例 3：同时提供 Params 与 StackArgBytes 时，显式 Params 优先。
bool testIndirectCallsiteParamsOverrideStackArgBytes() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-stack-arg-bytes-params", context);
  module.setDataLayout("e-p:64:64");
  (void)createIndirectStackPadFixture(
      module, "indirect_stack_bytes_params_caller");
  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_stack_bytes_params_caller", 0);
  hint.Params = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RDI", 64}, {"RSI", 64}};

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);

  llvm::Function *phase1Caller =
      module.getFunction("indirect_stack_bytes_params_caller");
  const llvm::CallBase *phase1Call =
      phase1Caller != nullptr ? findIndirectCall(*phase1Caller) : nullptr;
  const std::string phase1Inputs =
      indirectInputsMetadataText(phase1Call);
  bool ok = expect(phase1Call != nullptr &&
                       phase1Call->getMetadata("notdec.indirect_inputs") !=
                           nullptr,
                   "Phase 1 did not attach indirect_inputs metadata");
  ok &= expect(encodedIndirectSlotCount(phase1Inputs) == 2 &&
                   phase1Inputs.find("R,RDI,") != std::string::npos &&
                   phase1Inputs.find("R,RSI,") != std::string::npos &&
                   phase1Inputs.find("S,") == std::string::npos,
               "Phase 1 indirect_inputs metadata was not overridden by Params");

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "indirect Params+StackArgBytes left boundary nodes");
  llvm::Function *caller =
      module.getFunction("indirect_stack_bytes_params_caller");
  ok &= expect(caller != nullptr,
               "indirect Params+StackArgBytes caller is missing");
  const llvm::CallBase *call =
      caller != nullptr ? findIndirectCall(*caller) : nullptr;
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "explicit Params did not take priority over StackArgBytes");
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect Params+StackArgBytes");
}

// 负例 4：非 8 字节对齐的 StackArgBytes 被保守忽略，不误裁有效栈槽。
bool testIndirectCallsiteUnalignedStackArgBytesIgnored() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-stack-arg-bytes-unaligned", context);
  module.setDataLayout("e-p:64:64");
  (void)createIndirectStackPadFixture(
      module, "indirect_stack_bytes_unaligned_caller");
  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_stack_bytes_unaligned_caller", 5);

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "unaligned stack_arg_bytes left boundary nodes");
  llvm::Function *caller =
      module.getFunction("indirect_stack_bytes_unaligned_caller");
  ok &= expect(caller != nullptr,
               "unaligned stack_arg_bytes caller is missing");
  const llvm::CallBase *call =
      caller != nullptr ? findIndirectCall(*caller) : nullptr;
  ok &= expect(call != nullptr && call->arg_size() == 3,
               "unaligned stack_arg_bytes=5 trimmed a valid stack slot");
  if (call != nullptr && call->arg_size() == 3) {
    bool sawValidStackArg = false;
    for (const llvm::Use &arg : call->args()) {
      const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(arg.get());
      if (constant != nullptr &&
          constant->getZExtValue() == 0x2222333344445555ULL) {
        sawValidStackArg = true;
      }
    }
    ok &= expect(sawValidStackArg,
                 "unaligned stack_arg_bytes=5 lost the valid stack+8 arg");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after unaligned stack_arg_bytes");
}

// 正例 5：标准 x86-64 ABI 下间接尾调用的栈实参基准仍是 stack+8：
// stack_arg_bytes=8 保留 [entrySP+8] 的 8B 真实栈实参，裁剪 [entrySP+16]
// 的补位槽。
bool testIndirectTailCallsiteStackArgBytesUsesNoStackShift() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-tail-stack-arg-bytes", context);
  module.setDataLayout("e-p:64:64");
  attachIndirectStackArgBytesTestAbi(module, 8);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *functionPointer = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_tail_stack_arg_bytes_fp");
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage,
      "indirect_tail_stack_arg_bytes_caller", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
  storeRegister(builder, rsp, entryRsp, "RSP");
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1111), "RDI");
  llvm::Value *slot8 = builder.CreateIntToPtr(
      builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 8),
                        "outgoing.stack8.address"),
      ptrType, "outgoing.stack8.ptr");
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0xaaaaaaaabbbbbbbbULL), slot8);
  llvm::Value *slot16 = builder.CreateIntToPtr(
      builder.CreateAdd(entryRsp, llvm::ConstantInt::get(i64Type, 16),
                        "outgoing.stack16.address"),
      ptrType, "outgoing.stack16.ptr");
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0xccccccccddddddddULL), slot16);
  llvm::CallInst *tailCall = builder.CreateCall(
      llvm::FunctionType::get(voidType, {}, false), functionPointer, {});
  tailCall->setTailCall(true);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_tail_stack_arg_bytes_caller", 8);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "indirect tail stack_arg_bytes left boundary nodes");
  caller = module.getFunction("indirect_tail_stack_arg_bytes_caller");
  ok &= expect(caller != nullptr,
               "indirect tail stack_arg_bytes caller is missing");
  const llvm::CallBase *call =
      caller != nullptr ? findIndirectCall(*caller) : nullptr;
  ok &= expect(call != nullptr, "indirect tail stack_arg_bytes call missing");
  ok &= expect(call != nullptr &&
                   llvm::isa<llvm::CallInst>(call) &&
                   llvm::cast<llvm::CallInst>(call)->isTailCall(),
               "indirect tail call lost its tail marker");
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "tail stack_arg_bytes=8 did not keep stack+8 and trim stack+16");
  if (call != nullptr && call->arg_size() == 2) {
    const auto *registerArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    const auto *stackArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
    ok &= expect(registerArg != nullptr &&
                     registerArg->getZExtValue() == 0x1111ULL,
                 "tail stack_arg_bytes lost the RDI register argument");
    ok &= expect(stackArg != nullptr &&
                     stackArg->getZExtValue() == 0xaaaaaaaabbbbbbbbULL,
                 "tail stack_arg_bytes did not keep the stack+8 argument");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect tail stack_arg_bytes");
}

// 正例 6：Win64 风格 ABI 基准（stack pentry 从 stackOffset=40 起，
// StackShift=8）：stack_arg_bytes=8 保留 stack+40、裁掉 stack+48。
bool testIndirectCallsiteStackArgBytesWin64BaseOffset() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-stack-arg-bytes-win64", context);
  module.setDataLayout("e-p:64:64");
  attachIndirectStackArgBytesTestAbi(module, 40);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *functionPointer = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_win64_base_fp");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(voidType, {ptrType}, false));
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage,
      "indirect_win64_base_caller", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Type, 64), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
  llvm::Value *adjustedRsp = builder.CreateSub(
      entryRsp, llvm::ConstantInt::get(i64Type, 48), "RSP.adjust");
  storeRegister(builder, rsp, adjustedRsp, "RSP");
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1111), "RDI");
  llvm::Value *validSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 48),
      "outgoing.stack40.slot");
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x2222333344445555ULL), validSlot);
  llvm::Value *padSlot = builder.CreateInBoundsGEP(
      i8Type, frame, llvm::ConstantInt::get(i64Type, 56),
      "outgoing.stack48.slot");
  builder.CreateStore(
      llvm::ConstantInt::get(i64Type, 0x6666777788889999ULL), padSlot);
  builder.CreateCall(llvm::FunctionType::get(voidType, {}, false),
                     functionPointer, {});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_win64_base_caller", 8);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "indirect Win64 stack_arg_bytes left boundary nodes");
  llvm::Function *callerAfter = module.getFunction("indirect_win64_base_caller");
  ok &= expect(callerAfter != nullptr,
               "indirect Win64 stack_arg_bytes caller is missing");
  const llvm::CallBase *call =
      callerAfter != nullptr ? findIndirectCall(*callerAfter) : nullptr;
  ok &= expect(call != nullptr && call->arg_size() == 2,
               "Win64 stack_arg_bytes=8 did not keep stack+40 and trim stack+48");
  if (call != nullptr && call->arg_size() == 2) {
    const auto *registerArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(0));
    const auto *stackArg =
        llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(1));
    ok &= expect(registerArg != nullptr &&
                     registerArg->getZExtValue() == 0x1111ULL,
                 "Win64 stack_arg_bytes=8 dropped the RDI register argument");
    ok &= expect(stackArg != nullptr &&
                     stackArg->getZExtValue() == 0x2222333344445555ULL,
                 "Win64 stack_arg_bytes=8 did not keep the stack+40 argument");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after Win64 stack_arg_bytes");
}

// 正例 7：同一 caller 中的直接调用不会被 Indirect=true 的 stack_arg_bytes
// hint 误伤：间接调用按 hint 裁掉栈槽，直接调用仍保留自己的 stack+8 实参。
bool testIndirectHintDoesNotTrimDirectCallStackArg() {
  llvm::LLVMContext context;
  llvm::Module module("interface-indirect-hint-direct-call", context);
  module.setDataLayout("e-p:64:64");
  attachIndirectStackArgBytesTestAbi(module, 8);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_hint_direct_sink");
  auto *functionPointer = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_hint_direct_fp");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(voidType, {ptrType}, false));

  llvm::Function *directCallee = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "indirect_hint_direct_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", directCallee));
    llvm::Value *calleeRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *address = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64Type, 8), "stack.arg.address");
    llvm::Value *pointer = builder.CreateIntToPtr(address, ptrType);
    llvm::Value *argument =
        builder.CreateLoad(i64Type, pointer, "stack.arg.load");
    builder.CreateStore(argument, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage, "indirect_hint_direct_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8Type, 32), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *entryRsp = loadRegister(builder, rsp, "RSP", "RSP.entry");
    llvm::Value *adjustedRsp = builder.CreateSub(
        entryRsp, llvm::ConstantInt::get(i64Type, 16), "RSP.adjust");
    storeRegister(builder, rsp, adjustedRsp, "RSP");
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1111), "RDI");
    llvm::Value *stack8Slot = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 16),
        "outgoing.stack8.slot");
    builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0x3333444455556666ULL), stack8Slot);
    llvm::Value *stack16Slot = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 24),
        "outgoing.stack16.slot");
    builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0x777788889999aaaaULL), stack16Slot);
    builder.CreateCall(llvm::FunctionType::get(voidType, {}, false),
                       functionPointer, {});
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x2222), "RDI");
    builder.CreateStore(
        llvm::ConstantInt::get(i64Type, 0xbbbbccccddddeeeeULL), stack8Slot);
    builder.CreateCall(directCallee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeCallsiteHint hint = makeIndirectStackArgBytesHint(
      "indirect_hint_direct_caller", 0);
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);

  llvm::Function *phase1Caller =
      module.getFunction("indirect_hint_direct_caller");
  const llvm::CallBase *phase1Direct =
      phase1Caller != nullptr
          ? findCallTo(*phase1Caller, "indirect_hint_direct_callee")
          : nullptr;
  bool ok = expect(phase1Direct != nullptr &&
                       phase1Direct->getMetadata("notdec.indirect_inputs") ==
                           nullptr,
                   "Indirect=true hint attached indirect_inputs to direct call");

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "indirect hint direct-call test left boundary nodes");
  llvm::Function *callerAfter =
      module.getFunction("indirect_hint_direct_caller");
  directCallee = module.getFunction("indirect_hint_direct_callee");
  ok &= expect(callerAfter != nullptr && directCallee != nullptr,
               "indirect hint direct-call functions are missing");
  if (callerAfter == nullptr || directCallee == nullptr) {
    return false;
  }
  const llvm::CallBase *indirectCall = findIndirectCall(*callerAfter);
  ok &= expect(indirectCall != nullptr && indirectCall->arg_size() == 1,
               "Indirect hint did not trim the indirect call stack slots");
  if (indirectCall != nullptr && indirectCall->arg_size() == 1) {
    const auto *registerArg =
        llvm::dyn_cast<llvm::ConstantInt>(indirectCall->getArgOperand(0));
    ok &= expect(registerArg != nullptr &&
                     registerArg->getZExtValue() == 0x1111ULL,
                 "indirect hint call lost the RDI register argument");
  }
  const llvm::CallBase *directCall =
      findCallTo(*callerAfter, "indirect_hint_direct_callee");
  ok &= expect(directCall != nullptr &&
                   directCall->getCalledFunction() == directCallee,
               "direct call was damaged by the Indirect=true hint");
  ok &= expect(directCallee->arg_size() == 1 &&
                   directCallee->getArg(0)->getType()->isIntegerTy(64) &&
                   directCallee->getArg(0)->getName() == "stack+8.arg",
               "direct callee stack argument shape was damaged");
  ok &= expect(directCall != nullptr && directCall->arg_size() == 1,
               "Indirect=true hint trimmed the direct call stack argument");
  if (directCall != nullptr && directCall->arg_size() == 1) {
    const auto *stackArg =
        llvm::dyn_cast<llvm::ConstantInt>(directCall->getArgOperand(0));
    ok &= expect(stackArg != nullptr &&
                     stackArg->getZExtValue() == 0xbbbbccccddddeeeeULL,
                 "direct call stack argument was not the stack+8 value");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect hint direct-call test");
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
  ok &= testFloat32ZmmParamStaysFloatWithoutGapRead();
  ok &= testFloat32ZmmReturnStaysFloatWithoutGapRead();
  ok &= testDouble64ZmmParamStaysDouble();
  ok &= testHighBitMaskTestKeepsEntryParameter();
  ok &= testSparseHighBitAbiInputParamPropagatesAcrossCall();
  ok &= testMidRegisterNonAbiInputR12ParamBlocked();
  ok &= testNarrowParameterConnects();
  ok &= testPartialWriteThroughBitsUsePre();
  ok &= testCallOutSinksToSuccessorBlock();
  ok &= testPrologueReloadAfterClobberKeepsEntryParam();
  ok &= testUnknownExternalMultiCallsiteDoesNotInflate();
  ok &= testUnobservedExternalReturnStaysVoid();
  ok &= testKnownVarArgOpenDoesNotPassUntouchedEntry();
  ok &= testInternalVarArgRespectsAlZeroAndSkipsUntouchedZmm();
  ok &= testInternalVarArgPassesFloatWhenAlNonZero();
  ok &= testInternalVarArgDropsConsumedGpTail();
  ok &= testInternalVarArgKeepsConsumedTailBeforeNewTail();
  ok &= testInternalVarArgKeepsIndependentComputedTail();
  ok &= testInternalVarArgDropsFixedArgConditionScratchTail();
  ok &= testInternalVarArgDropsSelectArmScratchTail();
  ok &= testInternalVarArgDropsSelectDifferenceConstantScratchTail();
  ok &= testInternalVarArgKeepsScratchTailBeforeRealTail();
  ok &= testInternalVarArgKeepsConstantModeVarArg();
  ok &= testInternalVarArgKeepsDuplicateVarArgValue();
  ok &= testInternalVarArgHintOverridesScratchHeuristic();
  ok &= testInternalVarArgKeepsUnrelatedConstantMatchingSelectDiff();
  ok &= testInternalVarArgKeepsTailFromOverwrittenAllocaStore();
  ok &= testInternalVarArgKeepsTailFromCrossBlockAllocaStore();
  ok &= testInternalVarArgKeepsEarlierTailSelectArmUsedByOtherCallsite();
  ok &= testInternalVarArgKeepsEarlierTailPlainValueOperand();
  ok &= testInternalVarArgFloatHintDoesNotDisableGpScratchTrim();
  ok &= testInternalVarArgHintFallbackAfterReplacement();
  ok &= testDuplicateCallsiteIdInSiblingBlocks();
  ok &= testPassthroughToInferredUnknownExternalKeepsEntryParam();
  ok &= testVarArgPassthroughToInferredUnknownExternal();
  ok &= testKnownVoidExternalDeleteStaysVoid();
  ok &= testZeroArgKnownExternalObservedReturnMaterialized();
  ok &= testZeroArgKnownVoidExternalObservedReturnStaysVoid();
  ok &= testUdivti3ReturnsRaxAndRdxPair();
  ok &= testEraseDeadCalleeSavedStoreOnEscapedAndICmpFrame();
  ok &= testEraseMultiHopAndColdBlockPreservedCalleeSavedSaves();
  ok &= testInternalVarArgCallSkipsNonParamCallerEntryRegisters();
  ok &= testMultiCallsiteExternalReturnIntegerMajority();
  ok &= testMultiCallsiteExternalReturnFloatMajority();
  ok &= testSingleCallsiteExternalReturnKeepsFloatPriority();
  ok &= testFfmpegLibvaAndRehashPrototypes();
  ok &= testStdlibRbTreeInsertAndRebalanceIsVoid();
  ok &= testStdioExtAndPosixFadvisePrototypes();
  ok &= testPosixBatch2ExternalPrototypes();
  ok &= testHighFrequencyCLibraryPrototypes();
  ok &= testMsvcUcrtAndWin32Prototypes();
  ok &= testExternalFixedArgumentFromPriorCallRdx();
  ok &= testCallsiteSpOffsetPreservesNonZeroFrameStackArg();
  ok &= testEntryObservedLowBitsAfterFunctionRebuild();
  ok &= testMultiWriteAndOverlappingStackArgsRecovered();
  ok &= testReachingSaveSkipsLaterSlotReuseAndRebuildsBits();
  ok &= testOverlappingStackParamLoadsMergeToWidestSlot();
  ok &= testMutatedIncomingStackParamRewritesLoadsAndStoresToLocalAlloca();
  ok &= testUserExternalPrototypeNoreturnAndVoid();
  ok &= testPinnedSignaturesEndToEnd();
  ok &= testPartialPinnedReturnsPreservesMultiStackParamsRoot();
  ok &= testPartialPinnedReturnsPreservesMultiStackParamsCallee();
  ok &= testPartialPinnedParamsOnlyKeepsAutoReturn();
  ok &= testPartialPinnedParamsOnlyInternalCalleeCallSite();
  ok &= testPartialPinnedReturnsTruncatesMissingStackArgs();
  ok &= testPartialPinnedReturnsProtectedFromDIE();
  ok &= testPartialPinnedVoidCalleeBlocksReturnLeakEndToEnd();
  ok &= testExplicitEmptyParamsPinFixesZeroParams();
  ok &= testCallsiteVarArgHintIntZeroEndToEnd();
  ok &= testCallsiteIndirectParamsAndReturnsEndToEnd();
  ok &= testIndirectTailTrampolineHintsForwardParamsAndVoidReturn();
  ok &= testIndirectReturnHintMetadataOnlyPhase3();
  ok &= testTwoLevelVcallIndirectTailAndDirectPassesRdi();
  ok &= testTwoLevelVcallZeroOffsetSlotPassesRdi();
  ok &= testTwoLevelVcallRsiWithUsedRdiPassesTwoArgs();
  ok &= testTwoLevelVcallRsiWithUnusedRdiBlockedByGuard();
  ok &= testSingleLevelCallbackFieldNotTreatedAsVcall();
  ok &= testTwoLevelVcallBlockedByClobberBetweenLoadAndCall();
  ok &= testTwoLevelVcallThroughScratchRegisterStoreLoad();
  ok &= testThreeLevelTypeSlotVcallUntouchedRsiOnlyRdi();
  ok &= testThreeLevelTypeSlotVcallExplicitTwoArgs();
  ok &= testFourLevelTypeSlotVcallThroughRdi();
  ok &= testSingleLevelCallbackWithOffsetNotVcall();
  ok &= testEscapedFrameViaStoredPointerValueKeepsArgumentSaves();
  ok &= testVoidInternalCalleeDropsUnusedBoundaryCallInBeforeBodyRewrite();
  ok &= testX87UnknownExternalFstptReturnsFp80();
  ok &= testX87InternalLongDoubleReturnChain();
  ok &= testX87UnobservedCallOutThroughPushStaysZero();
  ok &= testVoidInternalCalleeBeforeCallerDropsClobberCallIn();
  ok &= testVoidInternalCalleeWithRawRegisterLoadKeepsCallIn();
  ok &= testAddressTakenStackParamRewritesToUnifiedLocal();
  ok &= testOutOfRangeStackParamEscapeIsNotRewritten();
  ok &= testPartiallyOverlappingFp80AndI64StackParamMerges();
  ok &= testDynamicSpCallsiteRecoversStackArgsWithoutFrameZeroFallback();
  ok &= testDynamicSpCallsiteDoesNotStealAcrossInterveningCall();
  ok &= testTailCallInPlaceStackOverwritePassesNewValue();
  ok &= testNonTailCallStackArgStillSubtractsStackShift();
  ok &= testTailCallStackStoreKeptWhenReloadedBeforeCall();
  ok &= testTailCallStackStoreKeptWhenAddressEscapesBeforeStore();
  ok &= testTailCallStackStoreKeptWhenOnlyPartiallyConsumed();
  ok &= testTailCallStackStoreKeptAcrossFence();
  ok &= testTailCallStackStoreKeptWhenAddressFeedsExitValue();
  ok &= testTailCallStackStoreKeptWhenAndIdentityFlowsToRax();
  ok &= testTailCallStackStoresErasedAcrossCommonRetBranch();
  ok &= testTailCallStackStoresKeptWhenCommonRetLoadsMemory();
  ok &= testTailCallStackStoresErasedWithLocalFrameReloadBeforeCall();
  ok &= testTailCallStackStoresKeptWithUnknownOrVolatileLoadBeforeCall();
  ok &= testStoreI80ExtractsHighSliceForPaddedStackSlot();
  ok &= testNonAbiRsiFakeReturnSlotEndToEnd();
  ok &= testNonAbiRsiLocalDefinitionKeepsReturnSlotEndToEnd();
  ok &= testExportedWrapperDoesNotLeakNonAbiFieldToInternalCallee();
  ok &= testNarrowOutgoingStackArgZextPassesR9();
  ok &= testNarrowOutgoingStackArgCoveredByLaterStore();
  ok &= testNarrowOutgoingStackArgOffsetMismatchNotUsed();
  ok &= testWin64MixedTypedParamSlots();
  ok &= testSysVMixedTypedParamSlots();
  ok &= testAArch64StorageUnitNameMapping();
  ok &= testAArch64Udivti3ReturnsX0X1Pair();
  ok &= testAArch64Low128VectorParamStaysI128();
  ok &= testAArch64D8EscapedFrameCalleeSaved();
  ok &= testAArch64D8BitAssembledEscapedFrameSave();
  ok &= testWin64Xmm6EscapedFrameCalleeSaved();
  ok &= testCyclicCalleeSavedSaveClosureInterface();
  ok &= testAArch64D8TruncLoadAndPartialReadMaskDeadSaves();
  ok &= testAArch64D8HighSliceAndLoopLshrSavesKept();
  ok &= testDeepDiamondCalleeSavedSaveInterface();
  ok &= testMixedPreservedRegistersCalleeSavedSaveKept();
  ok &= testAArch64D8CanaryCleanupDeletesDeadSaveAfterSimplification();
  ok &= testAArch64D8CanaryCleanupKeepsObservedSave();
  ok &= testAArch64ClosedPreservedSaveRestoreCycleErased();
  ok &= testAArch64ObservedSaveRestoreCycleKept();
  ok &= testAArch64OverlappingEscapedStorePreventsCycleErase();
  ok &= testAArch64ClosedCycleErasedWithLocalFramePtrStoredInLowSlot();
  ok &= testAArch64ClosedCycleKeptWithUnknownEscape();
  ok &= testAArch64ClosedCycleSplitHiLoOrShlErased();
  ok &= testAArch64ClosedCycleSplitHiLoOrShlNonPreservedHiKept();
  ok &= testEscapedFrameSplitPartialReadR15SaveErased();
  ok &= testEscapedFrameSplitPartialReadR15SaveKeptWhenHighUnpreserved();
  ok &= testEscapedFrameLow32PartialReadR15SaveErased();
  ok &= testCalleeSavedSaveAnalysisOrShlGuard();
  ok &= testAArch64CallerSavedPartialReadToOutgoingStackArgBecomesParam();
  ok &= testI32ExternalReturnDoesNotEmitHigh32ClobberRead();
  ok &= testFloatingPointControlRegistersEndToEnd();
  ok &= testDeterministicLocalBoundaryOrder();
  ok &= testDeadInterfaceEliminationPrunesDeadReturnFieldAndCascadingPartialReadAndParam();
  ok &=
      testDeadInterfaceEliminationRemapsStructAndPreservesUnusedScalarReturn();
  ok &= testDeadInterfaceEliminationRemapsRegisterInterfaceMetadata();
  ok &= testDeadInterfaceEliminationDropsRegisterMetadataForAllDeadParams();
  ok &= testDeadInterfaceEliminationHandlesSelfRecursion();
  ok &= testDeadInterfaceEliminationGuardsExternalRootAddrTakenPinnedAndSound();
  ok &= testDeadInterfaceEliminationGuardsEscapingStructReturnAndStoredParam();
  ok &=
      testDeadInterfaceEliminationPrunesSelfRecursiveDeadReturnFieldThroughPhi();
  ok &= testDeadInterfaceEliminationPrunesMutuallyRecursiveDeadReturnField();
  ok &= testDeadInterfaceEliminationKeepsSelfRecursiveLiveReturnField();
  ok &=
      testDeadInterfaceEliminationKeepsSelfRecursiveFieldUsedInICmpCondition();
  ok &= testDeadInterfaceEliminationDirectReturnStructCallGBeforeF();
  ok &= testDeadInterfaceEliminationDirectReturnStructCallFBeforeG();
  ok &= testDeadInterfaceEliminationPrunesDeadNonAbiScalarReturn();
  ok &= testDeadInterfaceEliminationRejectsMalformedScalarReturnMetadata();
  ok &= testDeadInterfaceEliminationGuardsMustTailReturn();
  ok &= testTier2NonAbiPartialPathAndSoftIndirectDoNotWidenInternalReturnEndToEnd();
  ok &= testIndirectFloatArgGuessDoesNotPolluteIntegerHelperWithDoubleReturnEndToEnd();
  ok &= testConditionalNonAbiEntryR10ClassicPhiContainmentEndToEnd();
  ok &= testConditionalNonAbiEntryR10SelectContainmentEndToEnd();
  ok &= testUnconditionalNonAbiEntryR10KeepsParamEndToEnd();
  ok &= testEpilogueOffsetFlagsAllowTailStoreCleanup();
  ok &= testEpilogueOffsetEscapesKeepTailStackStore();
  ok &= testRspSummaryPhiUniformOffsetCleansTailStore();
  ok &= testRspSummaryPhiDivergentOffsetKeepsTailStore();
  ok &= testEpilogueFlagPhiInCommonRetAllowsTailStoreCleanup();
  ok &= testEpilogueFlagPhiFeedingBranchOrRetKeepsTailStore();
  ok &= testTailStoreLocalReloadSingleVsMultiAddressSpace();
  ok &= testValueExpressionGepIndexAddressSpace();
  ok &= testNativeRegisterGlobalHelpers();
  ok &= testUnsafeStackSlotEntryLoadBeforeBarrierReplaced();
  ok &= testUnsafeStackSlotLoadAfterEntryBarrierNotReplaced();
  ok &= testUnsafeStackSlotLoadAfterSameBlockOverwriteNotReplaced();
  ok &= testUnsafeStackSlotLoadAfterShadowStoreNotReplaced();
  ok &= testUnsafeStackSlotLoadAfterOutOfBoundsNativeStoreNotReplaced();
  ok &= testUnsafeStackSlotLoadAfterUserOpCallNotReplaced();
  ok &= testIndirectCallsiteStackArgBytesTrimsPadSlotEndToEnd();
  ok &= testIndirectCallsiteStackArgBytesObservesEntryRegisterStackArg();
  ok &= testIndirectCallsiteStackArgBytesZeroTrimsAllStackSlots();
  ok &= testIndirectCallsiteParamsOverrideStackArgBytes();
  ok &= testIndirectCallsiteUnalignedStackArgBytesIgnored();
  ok &= testIndirectTailCallsiteStackArgBytesUsesNoStackShift();
  ok &= testIndirectCallsiteStackArgBytesWin64BaseOffset();
  ok &= testIndirectHintDoesNotTrimDirectCallStackArg();
  return ok ? 0 : 1;
}
