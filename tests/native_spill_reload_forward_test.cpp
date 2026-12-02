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

// FUN_2a3840 的语义：局部帧地址先经 ptrtoint 存进 @RDI，再在调用点作为输出
// 结构体缓冲区交给 callee。帧对象实际已经逃逸，整个函数必须跳过前向；否则
// 跨块保存分支会把 store i64 0 前向到调用后的 reload，并删掉这个 store。
bool testPtrToIntEscapedFrameImpl(bool forwardCrossBlockSaves) {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-ptrtoint-escape", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)rsp;

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee outParam = module.getOrInsertFunction(
      "out_param",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false));

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "ptrtoint_escaped", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(0)}, "out.slot");
  llvm::StoreInst *zeroStore =
      builder.CreateStore(builder.getInt64(0), slot);
  llvm::Value *frameAddress = builder.CreatePtrToInt(frame, builder.getInt64Ty(),
                                                     "frame.addr");
  builder.CreateStore(frameAddress, rdi);
  builder.CreateCall(outParam);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  builder.CreateBr(exit);
  llvm::IRBuilder<> exitBuilder(exit);
  llvm::LoadInst *reload =
      exitBuilder.CreateLoad(exitBuilder.getInt64Ty(), slot, "reload");
  exitBuilder.CreateStore(reload, rdi);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {rdi}, forwardCrossBlockSaves);
  bool ok = summary.Forwards == 0;
  ok &= summary.SkippedEscapedFunctions == 1;
  ok &= zeroStore->getParent() != nullptr;
  ok &= reload->getParent() != nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "ptrtoint-escaped frame was forwarded (cross_block="
              << forwardCrossBlockSaves << ")\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

bool testPtrToIntEscapedFrameDoesNotForwardAcrossCall() {
  bool ok = testPtrToIntEscapedFrameImpl(/*forwardCrossBlockSaves=*/false);
  ok &= testPtrToIntEscapedFrameImpl(/*forwardCrossBlockSaves=*/true);
  return ok;
}

// 非寄存器常量的帧槽初始化（store i64 0）不是 callee-saved 保存/恢复对：
// 跨块前向不能把它当保存值转发到调用后的 reload，更不能删掉这个 store。
bool testCrossBlockSkipsNonRegisterConstantStore() {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-cross-block-constant", context);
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
      type, llvm::GlobalValue::InternalLinkage, "constant_slot", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(0)}, "zero.slot");
  llvm::StoreInst *zeroStore =
      builder.CreateStore(builder.getInt64(0), slot);
  builder.CreateCall(callee);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  builder.CreateBr(exit);
  llvm::IRBuilder<> exitBuilder(exit);
  llvm::LoadInst *reload =
      exitBuilder.CreateLoad(exitBuilder.getInt64Ty(), slot, "reload");
  exitBuilder.CreateStore(reload, r9);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {r9}, /*forwardCrossBlockSaves=*/true);
  bool ok = summary.Forwards == 0;
  ok &= zeroStore->getParent() != nullptr;
  ok &= reload->getParent() != nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "cross-block forwarded a non-register constant store\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

// 8 字节保存 store 与同 alloca 上 offset=4 的 8 字节写字节重叠（即使 offset
// 不同），该槽不能跨块前向；恢复 load 必须保留。
bool testCrossBlockSkipsOverlappingStore() {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-cross-block-overlap", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)rsp;

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "overlapping_slot", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), r9, "value");
  llvm::Value *other = builder.CreateLoad(builder.getInt64Ty(), r10, "other");
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(0)}, "slot0");
  llvm::Value *slot4 = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(4)}, "slot4");
  llvm::StoreInst *save = builder.CreateStore(value, slot0);
  builder.CreateStore(other, slot4);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  builder.CreateBr(exit);
  llvm::IRBuilder<> exitBuilder(exit);
  llvm::LoadInst *reload =
      exitBuilder.CreateLoad(exitBuilder.getInt64Ty(), slot0, "reload");
  exitBuilder.CreateStore(reload, r9);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {r9, r10}, /*forwardCrossBlockSaves=*/true);
  bool ok = summary.Forwards == 0;
  ok &= save->getParent() != nullptr;
  ok &= reload->getParent() != nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "cross-block forwarded a byte-overlapping store\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

// 既有的 callee-saved 跨块保存/恢复用例：单个无重叠的寄存器保存 store 支配
// exit 块的恢复 load 时，仍然要能整对前向并删除保存 store。
bool testCrossBlockForwardsCalleeSavedRegister() {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-cross-block-register", context);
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
      type, llvm::GlobalValue::InternalLinkage, "callee_saved_slot", module);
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
      {builder.getInt64(0), builder.getInt64(8)}, "save.slot");
  llvm::StoreInst *save = builder.CreateStore(value, slot);
  builder.CreateCall(callee);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  builder.CreateBr(exit);
  llvm::IRBuilder<> exitBuilder(exit);
  llvm::LoadInst *reload =
      exitBuilder.CreateLoad(exitBuilder.getInt64Ty(), slot, "reload");
  exitBuilder.CreateStore(reload, r9);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {r9}, /*forwardCrossBlockSaves=*/true);
  bool ok = summary.Forwards == 1;
  ok &= reload->getParent() == nullptr;
  ok &= save->getParent() == nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "callee-saved cross-block forwarding regressed\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

// 恢复 load 已前向之后，若同 alloca 上还有字节重叠的剩余 load（offset 不同），
// 保存 store 仍然是这些字节的读者，不能删除。
bool testCrossBlockKeepsSaveWithOverlappingLoad() {
  llvm::LLVMContext context;
  llvm::Module module("spill-reload-cross-block-overlap-load", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)rsp;

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "overlapping_load", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), r9, "value");
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(0)}, "slot0");
  llvm::Value *slot4 = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(4)}, "slot4");
  llvm::StoreInst *save = builder.CreateStore(value, slot0);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  builder.CreateBr(exit);
  llvm::IRBuilder<> exitBuilder(exit);
  llvm::LoadInst *reload =
      exitBuilder.CreateLoad(exitBuilder.getInt64Ty(), slot0, "reload");
  llvm::LoadInst *overlapping =
      exitBuilder.CreateLoad(exitBuilder.getInt64Ty(), slot4, "overlapping");
  exitBuilder.CreateStore(reload, r9);
  exitBuilder.CreateStore(overlapping, r10);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::forwardNativeSpillReloads(
      module, "RSP", {r9, r10}, /*forwardCrossBlockSaves=*/true);
  bool ok = summary.Forwards == 1;
  ok &= reload->getParent() == nullptr;
  ok &= overlapping->getParent() != nullptr;
  ok &= save->getParent() != nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "save store with overlapping reader was deleted\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

bool testCrossBlockDoesNotForwardNonRegisterConstantOrOverlappingStore() {
  bool ok = testCrossBlockSkipsNonRegisterConstantStore();
  ok &= testCrossBlockSkipsOverlappingStore();
  ok &= testCrossBlockKeepsSaveWithOverlappingLoad();
  ok &= testCrossBlockForwardsCalleeSavedRegister();
  return ok;
}

} // namespace

int main() {
  bool ok = testForwardsReload();
  ok &= testKeepsUnforwardedOutgoingStackArgument();
  ok &= testSkipsEscapedFrame();
  ok &= testPtrToIntEscapedFrameDoesNotForwardAcrossCall();
  ok &= testCrossBlockDoesNotForwardNonRegisterConstantOrOverlappingStore();
  return ok ? 0 : 1;
}
