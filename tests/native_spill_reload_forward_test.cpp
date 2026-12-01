#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <iostream>

namespace {

llvm::GlobalVariable *createRegisterGlobal(llvm::Module &module,
                                           llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *global = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, name);
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "space=register"),
      llvm::MDString::get(context, "offset=0"),
      llvm::MDString::get(context, "size=8"),
      llvm::MDString::get(context, "name=" + name.str()),
  };
  global->setMetadata("notdec.register", llvm::MDNode::get(context, fields));
  return global;
}

bool testForwardsReload() {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-forward", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)rsp;

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee callee = module.getOrInsertFunction(
      "callee", llvm::FunctionType::get(llvm::Type::getVoidTy(context), false));

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "spill_function", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), r9, "value");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(24)}, "slot");
  builder.CreateStore(value, slot);
  builder.CreateCall(callee);
  llvm::LoadInst *reload =
      builder.CreateLoad(builder.getInt64Ty(), slot, "reload");
  builder.CreateStore(reload, r9);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {r9});
  bool ok = summary.Forwards == 1;
  ok &= reload->getParent() == nullptr;
  // store @R9 的 value 应该直接是原 load @R9。
  llvm::StoreInst *storeToRegister = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr && store->getPointerOperand() == r9) {
      storeToRegister = store;
      break;
    }
  }
  ok &= storeToRegister != nullptr && storeToRegister->getValueOperand() == value;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "spill/reload forwarding failed\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

// 调用点的传出栈实参是"单次写、函数内无 load"的帧槽 store，它的 reader
// 在 callee 里。跨块保存/恢复前向只能删除真正被前向过的保存 store，绝不能
// 按"单次写且无 load"的泛化条件删除这种实参 store。
bool testKeepsUnforwardedOutgoingStackArgument() {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-outgoing-arg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)rsp;

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee callee = module.getOrInsertFunction(
      "callee32", llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                          {llvm::Type::getInt32Ty(context)},
                                          false));

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "outgoing_arg", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), r9, "value");
  llvm::Value *truncated =
      builder.CreateTrunc(value, builder.getInt32Ty(), "arg32");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(0)}, "outgoing.slot");
  llvm::StoreInst *outgoing = builder.CreateStore(truncated, slot);
  builder.CreateCall(callee, {builder.getInt32(0)});
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {r9}, /*forwardCrossBlockSaves=*/true);
  bool ok = summary.Forwards == 0;
  ok &= outgoing->getParent() != nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "unforwarded outgoing stack argument was deleted\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

bool testSkipsEscapedFrame() {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-escape", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)rsp;

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee escape = module.getOrInsertFunction(
      "escape", llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                        {llvm::PointerType::get(context, 0)},
                                        false));

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "escaped_function", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  builder.CreateCall(escape, {frame});
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), r9, "value");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(24)}, "slot");
  builder.CreateStore(value, slot);
  llvm::LoadInst *reload =
      builder.CreateLoad(builder.getInt64Ty(), slot, "reload");
  builder.CreateStore(reload, r9);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {r9});
  bool ok = summary.Forwards == 0 && summary.SkippedEscapedFunctions == 1;
  ok &= reload->getParent() != nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "escaped frame was not skipped\n";
  }
  return ok;
}

} // namespace

int main() {
  bool ok = testForwardsReload();
  ok &= testKeepsUnforwardedOutgoingStackArgument();
  ok &= testSkipsEscapedFrame();
  return ok ? 0 : 1;
}
