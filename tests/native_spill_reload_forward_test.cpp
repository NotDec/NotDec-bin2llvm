#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"
#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <cstdint>
#include <iostream>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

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

// 未建模 Sleigh userop（这里用真实的 packsswb 名字）的结果写进 native frame
// 后，后续用不同 offset 的窄 load 读同一片字节。cleanup 不能因为 store 指针
// 与 load 指针不是同一个 SSA 值就认定"槽没有被读"而删掉这条 16 字节 store。
// 真实 case：O2/dir::strmode 的 `packsswb %xmm2,%xmm4; movdqa %xmm4,-0x18(%rsp)`
// 被删后，后续 `testb $1,-0xd(%rsp)` 读到 undef，select 折成 'r' 而不是 '-'。
bool testCleanupKeepsUseropVectorStoreReadByNarrowLoads() {
  llvm::LLVMContext context;
  llvm::Module module("stack-cleanup-userop-vector-store", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)rsp;
  llvm::GlobalVariable *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt8Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee packsswb = module.getOrInsertFunction(
      "notdec.register.userop.packsswb.i128.i128.i128",
      llvm::FunctionType::get(llvm::Type::getInt128Ty(context),
                              {llvm::Type::getInt128Ty(context),
                               llvm::Type::getInt128Ty(context)},
                              false));

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "strmode_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});

  llvm::Constant *zero128 =
      llvm::ConstantInt::get(llvm::Type::getInt128Ty(context), 0);
  llvm::Value *packsswbArgs[] = {zero128, zero128};
  llvm::CallInst *packed =
      builder.CreateCall(packsswb, packsswbArgs, "packed");
  llvm::StoreInst *vectorStore = builder.CreateStore(packed, frame);
  // 逃逸帧里另一条没有本地读的 userop 结果 store：它是帧内容（callee 可能
  // 读取），不是寄存器保存链，cleanup 也必须保留。
  llvm::Value *secondSlot = builder.CreateInBoundsGEP(
      builder.getInt8Ty(), frame, builder.getInt64(16), "second.slot");
  llvm::CallInst *packed2 =
      builder.CreateCall(packsswb, packsswbArgs, "packed2");
  llvm::StoreInst *unreadVectorStore =
      builder.CreateStore(packed2, secondSlot);
  // 普通寄存器 spill store：逃逸帧里仍然走"是否有重叠 load"的活性判据。
  // 它在 +40..+47，随后 +41 的 1 字节 load 只覆盖其中一个字节；旧实现只比
  // 指针身份同样会误删。
  llvm::Value *spillSlot = builder.CreateInBoundsGEP(
      builder.getInt8Ty(), frame, builder.getInt64(40), "spill.slot");
  llvm::Value *spillValue = builder.CreateLoad(builder.getInt64Ty(), r9);
  llvm::StoreInst *spillStore = builder.CreateStore(spillValue, spillSlot);
  llvm::Value *spillByteSlot = builder.CreateInBoundsGEP(
      builder.getInt8Ty(), frame, builder.getInt64(41), "spill.byte.slot");
  llvm::LoadInst *spillByte =
      builder.CreateLoad(builder.getInt8Ty(), spillByteSlot, "spill.byte");
  builder.CreateStore(spillByte, sink);

  // 与 strmode 相同：从同一 alloca 的 +1..+11 逐字节读取。
  std::vector<llvm::LoadInst *> loads;
  for (int64_t offset : {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11}) {
    llvm::Value *slot = builder.CreateInBoundsGEP(
        builder.getInt8Ty(), frame, builder.getInt64(offset), "slot");
    loads.push_back(builder.CreateLoad(builder.getInt8Ty(), slot, "byte"));
    builder.CreateStore(loads.back(), sink);
  }
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackFrameCleanupOptions options;
  options.StackPointerRegister = "RSP";
  options.Registers = {"RSP"};
  auto summary =
      notdec::bin2llvm::runNativeStackFrameCleanup(module, options);

  bool ok = summary.StackAllocaStoresRemoved == 0;
  ok &= vectorStore->getParent() != nullptr;
  ok &= unreadVectorStore->getParent() != nullptr;
  ok &= spillStore->getParent() != nullptr;
  ok &= spillByte->getParent() != nullptr;
  ok &= packed->getParent() != nullptr;
  ok &= packed2->getParent() != nullptr;
  for (llvm::LoadInst *load : loads) {
    ok &= load->getParent() != nullptr;
  }
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "cleanup deleted a partially read vector store\n";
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

bool testNativeFrameUtilsAllocaClassification() {
  llvm::LLVMContext context;
  llvm::Module module("frame-utils-alloca-classification", context);
  auto *fnType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::InternalLinkage, "classification", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i8Ty = builder.getInt8Ty();
  llvm::AllocaInst *native =
      builder.CreateAlloca(i8Ty, nullptr, "notdec_stack.native");
  llvm::AllocaInst *nativeDerived =
      builder.CreateAlloca(i8Ty, nullptr, "notdec_stack.native.ptr");
  llvm::AllocaInst *aligned =
      builder.CreateAlloca(i8Ty, nullptr, "notdec_stack.aligned");
  llvm::AllocaInst *shadow =
      builder.CreateAlloca(i8Ty, nullptr, "notdec_stack.shadow.8");
  llvm::AllocaInst *other =
      builder.CreateAlloca(i8Ty, nullptr, "notdec_stack.other");
  llvm::AllocaInst *unnamed = builder.CreateAlloca(i8Ty);
  builder.CreateRetVoid();

  bool ok = true;
  auto check = [&](bool condition, llvm::StringRef message) {
    if (!condition) {
      std::cerr << message.str() << "\n";
      ok = false;
    }
  };

  check(notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.native"),
        "native prefix rejected");
  check(notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.native.ptr"),
        "native derived prefix rejected");
  check(notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.aligned"),
        "aligned prefix rejected by default");
  check(notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.shadow.8"),
        "shadow prefix rejected by default");
  check(!notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.other"),
        "non-frame prefix accepted");
  check(!notdec::bin2llvm::isNativeStackAllocaName("notdec_stack"),
        "bare namespace prefix accepted");
  check(!notdec::bin2llvm::isNativeStackAllocaName(""), "empty name accepted");
  check(!notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.aligned",
                                                   /*includeAligned=*/false),
        "aligned prefix accepted while excluded");
  check(notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.shadow",
                                                  /*includeAligned=*/false,
                                                  /*includeShadow=*/true),
        "shadow prefix rejected while aligned excluded");
  check(!notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.shadow",
                                                   /*includeAligned=*/true,
                                                   /*includeShadow=*/false),
        "shadow prefix accepted while shadow excluded");
  check(notdec::bin2llvm::isNativeStackAllocaName("notdec_stack.native",
                                                  /*includeAligned=*/false,
                                                  /*includeShadow=*/false),
        "native prefix rejected while optional prefixes excluded");

  check(notdec::bin2llvm::isNativeStackAlloca(*native), "native alloca rejected");
  check(notdec::bin2llvm::isNativeStackAlloca(*nativeDerived),
        "native derived alloca rejected");
  check(notdec::bin2llvm::isNativeStackAlloca(*aligned),
        "aligned alloca rejected");
  check(notdec::bin2llvm::isNativeStackAlloca(*shadow),
        "shadow alloca rejected");
  check(!notdec::bin2llvm::isNativeStackAlloca(*other),
        "other alloca accepted");
  check(!notdec::bin2llvm::isNativeStackAlloca(*unnamed),
        "unnamed alloca accepted");
  check(!notdec::bin2llvm::isNativeStackAlloca(*aligned,
                                               /*includeAligned=*/false),
        "aligned alloca accepted while excluded");
  check(notdec::bin2llvm::isNativeStackAlloca(*shadow,
                                              /*includeAligned=*/false,
                                              /*includeShadow=*/true),
        "shadow alloca rejected while aligned excluded");
  check(!notdec::bin2llvm::isNativeStackAlloca(*shadow,
                                               /*includeAligned=*/true,
                                               /*includeShadow=*/false),
        "shadow alloca accepted while shadow excluded");
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "native frame alloca classification failed\n";
  }
  return ok;
}

bool testNativeFrameUtilsPeelLosslessBitReassembly() {
  llvm::LLVMContext context;
  llvm::Module module("frame-utils-peel", context);
  llvm::Type *i32Ty = llvm::Type::getInt32Ty(context);
  auto *fnType = llvm::FunctionType::get(i32Ty, {i32Ty, i32Ty}, false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::InternalLinkage, "peel", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Argument *x = function->getArg(0);
  llvm::Argument *y = function->getArg(1);

  // [0,8): zext(trunc x to i8)
  llvm::Value *leaf0 =
      builder.CreateZExt(builder.CreateTrunc(x, builder.getInt8Ty()), i32Ty);
  // [8,24): shl(zext(trunc(lshr x, 8) to i16), 8)
  llvm::Value *lshr8 = builder.CreateLShr(x, builder.getInt32(8));
  llvm::Value *trunc1 = builder.CreateTrunc(lshr8, builder.getInt16Ty());
  llvm::Value *leaf1 =
      builder.CreateShl(builder.CreateZExt(trunc1, i32Ty),
                        builder.getInt32(8));
  // [24,32): shl(lshr x, 24), 24
  llvm::Value *lshr24 = builder.CreateLShr(x, builder.getInt32(24));
  llvm::Value *leaf2 = builder.CreateShl(lshr24, builder.getInt32(24));
  llvm::Value *threeWay =
      builder.CreateOr(builder.CreateOr(leaf0, leaf1), leaf2, "threeway");

  // Overlapping leaves: [0,16), [8,24), [24,32).
  llvm::Value *overlapLeaf0 =
      builder.CreateZExt(builder.CreateTrunc(x, builder.getInt16Ty()), i32Ty);
  llvm::Value *overlapTree =
      builder.CreateOr(builder.CreateOr(overlapLeaf0, leaf1), leaf2,
                       "overlap");

  // Missing leaf: [0,8), [8,24), [24,30) leaves bits [30,32) uncovered.
  llvm::Value *trunc6 = builder.CreateTrunc(lshr24, builder.getIntNTy(6));
  llvm::Value *missingLeaf =
      builder.CreateShl(builder.CreateZExt(trunc6, i32Ty),
                        builder.getInt32(24));
  llvm::Value *missingTree =
      builder.CreateOr(builder.CreateOr(leaf0, leaf1), missingLeaf,
                       "missing");

  // Mixed source: leaves 0/1 derive from x, leaf 2 derives from y.
  llvm::Value *leaf2FromY =
      builder.CreateShl(builder.CreateLShr(y, builder.getInt32(24)),
                        builder.getInt32(24));
  llvm::Value *mixedTree =
      builder.CreateOr(builder.CreateOr(leaf0, leaf1), leaf2FromY, "mixed");

  builder.CreateRet(threeWay);

  bool ok = true;
  ok &= notdec::bin2llvm::peelLosslessBitReassembly(
            static_cast<const llvm::Value *>(threeWay)) == x;
  ok &= notdec::bin2llvm::peelLosslessBitReassembly(threeWay) == x;
  ok &= notdec::bin2llvm::peelLosslessBitReassembly(
            static_cast<const llvm::Value *>(overlapTree)) == nullptr;
  ok &= notdec::bin2llvm::peelLosslessBitReassembly(
            static_cast<const llvm::Value *>(missingTree)) == nullptr;
  ok &= notdec::bin2llvm::peelLosslessBitReassembly(
            static_cast<const llvm::Value *>(mixedTree)) == nullptr;
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "lossless bit reassembly peel failed\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

bool testNativeFrameUtilsConstantOffsets() {
  llvm::LLVMContext context;
  llvm::Module module("frame-utils-offsets", context);
  module.setDataLayout("e-p:64:64");
  auto *fnType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::InternalLinkage, "offsets", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i8Ty = builder.getInt8Ty();
  llvm::Type *i32Ty = builder.getInt32Ty();
  llvm::Type *i64Ty = builder.getInt64Ty();
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  const llvm::DataLayout &layout = module.getDataLayout();

  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                           "notdec_stack.native");
  llvm::AllocaInst *aligned =
      builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 32), nullptr,
                           "notdec_stack.aligned");
  llvm::AllocaInst *shadow =
      builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 32), nullptr,
                           "notdec_stack.shadow");
  llvm::AllocaInst *other =
      builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 32), nullptr, "other");

  llvm::Value *gep8 =
      builder.CreateInBoundsGEP(i8Ty, frame, {builder.getInt64(8)}, "gep8");
  llvm::Value *gep12 =
      builder.CreateInBoundsGEP(i8Ty, gep8, {builder.getInt64(4)}, "gep12");
  llvm::Value *gep16 =
      builder.CreateInBoundsGEP(i8Ty, frame, {builder.getInt64(16)}, "gep16");
  llvm::Value *framePtrInt = builder.CreatePtrToInt(gep16, i64Ty);
  llvm::Value *frameBaseInt = builder.CreatePtrToInt(frame, i64Ty);
  llvm::Value *added =
      builder.CreateAdd(framePtrInt, builder.getInt64(24), "added");
  llvm::Value *addedLeft =
      builder.CreateAdd(builder.getInt64(24), framePtrInt, "added.left");
  llvm::Value *subbed =
      builder.CreateSub(added, builder.getInt64(8), "subbed");
  llvm::Value *intToptr = builder.CreateIntToPtr(added, ptrTy, "inttoptr");

  // Lossless 64-bit reassembly from 32-bit halves:
  //   or (zext (trunc p to i32), shl(zext(trunc(lshr p, 32) to i32), 32))
  llvm::Value *lowLeaf =
      builder.CreateZExt(builder.CreateTrunc(framePtrInt, i32Ty), i64Ty);
  llvm::Value *highShift = builder.CreateLShr(framePtrInt, builder.getInt64(32));
  llvm::Value *highLeaf =
      builder.CreateShl(builder.CreateZExt(
                            builder.CreateTrunc(highShift, i32Ty), i64Ty),
                        builder.getInt64(32));
  llvm::Value *reassembled =
      builder.CreateOr(lowLeaf, highLeaf, "reassembled");
  llvm::Value *reassembledPlus16 =
      builder.CreateAdd(reassembled, builder.getInt64(16), "reassembled.plus");
  llvm::Value *reassembledPtr =
      builder.CreateIntToPtr(reassembledPlus16, ptrTy, "reassembled.ptr");

  llvm::Value *alignedPtr =
      builder.CreateInBoundsGEP(i8Ty, aligned, {builder.getInt64(4)}, "aligned.ptr");
  llvm::Value *shadowPtr =
      builder.CreateInBoundsGEP(i8Ty, shadow, {builder.getInt64(8)}, "shadow.ptr");
  llvm::Value *otherPtr =
      builder.CreateInBoundsGEP(i8Ty, other, {builder.getInt64(0)}, "other.ptr");
  llvm::Value *alignedPtrInt = builder.CreatePtrToInt(alignedPtr, i64Ty);

  const int64_t i64Max = std::numeric_limits<int64_t>::max();
  const int64_t i64Min = std::numeric_limits<int64_t>::min();
  llvm::Value *extremeMax = builder.CreateAdd(
      frameBaseInt, builder.getInt64(static_cast<uint64_t>(i64Max)),
      "extreme.max");
  llvm::Value *overflowAdd = builder.CreateAdd(
      extremeMax, builder.getInt64(1), "overflow.add");
  llvm::Value *extremeMin = builder.CreateAdd(
      frameBaseInt, builder.getInt64(static_cast<uint64_t>(i64Min)),
      "extreme.min");
  llvm::Value *overflowSub = builder.CreateSub(
      extremeMin, builder.getInt64(1), "overflow.sub");

  builder.CreateRetVoid();

  bool ok = true;
  auto checkFrameOffset =
      [&](std::optional<std::pair<llvm::AllocaInst *, int64_t>> result,
          const llvm::AllocaInst *expectedFrame, int64_t expectedOffset,
          llvm::StringRef message) {
        if (!result || result->first != expectedFrame ||
            result->second != expectedOffset) {
          std::cerr << message.str() << "\n";
          ok = false;
        }
      };
  auto checkNoFrameOffset =
      [&](std::optional<std::pair<llvm::AllocaInst *, int64_t>> result,
          llvm::StringRef message) {
        if (result) {
          std::cerr << message.str() << "\n";
          ok = false;
        }
      };
  auto checkTargetOffset = [&](llvm::Value *value, int64_t expectedOffset,
                               llvm::StringRef message) {
    int64_t offset = 0;
    if (!notdec::bin2llvm::resolveConstantAllocaOffset(value, frame, offset) ||
        offset != expectedOffset) {
      std::cerr << message.str() << "\n";
      ok = false;
    }
  };
  auto checkIntegerTargetOffset = [&](llvm::Value *value, int64_t expectedOffset,
                                      bool expectedMatch,
                                      llvm::StringRef message) {
    int64_t offset = 0;
    bool matched =
        notdec::bin2llvm::resolveIntegerFrameOffset(value, frame, offset);
    if (matched != expectedMatch ||
        (matched && offset != expectedOffset)) {
      std::cerr << message.str() << "\n";
      ok = false;
    }
  };

  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(gep12, layout), frame,
      12, "GEP chain offset mismatch");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(intToptr, layout),
      frame, 40, "inttoptr(add(ptrtoint, ...)) offset mismatch");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(added, layout),
      frame, 40, "integer add offset mismatch");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(addedLeft,
                                                                layout),
      frame, 40, "integer add (constant on lhs) offset mismatch");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(subbed, layout),
      frame, 32, "integer sub offset mismatch");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(reassembled,
                                                                layout),
      frame, 16, "peeled reassembly offset mismatch");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(
          reassembledPlus16, layout),
      frame, 32, "add(peel(or), off) offset mismatch");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(reassembledPtr,
                                                         layout),
      frame, 32, "inttoptr(add(peel(or), off)) offset mismatch");
  checkTargetOffset(gep12, 12, "target alloca GEP offset mismatch");
  checkTargetOffset(reassembledPtr, 32,
                    "target alloca reassembled pointer offset mismatch");
  checkIntegerTargetOffset(subbed, 32, true,
                           "target alloca integer offset mismatch");
  checkIntegerTargetOffset(overflowAdd, 0, false,
                           "target alloca overflow add accepted");
  checkIntegerTargetOffset(overflowSub, 0, false,
                           "target alloca overflow sub accepted");

  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(alignedPtr, layout),
      aligned, 4, "aligned alloca rejected by default");
  checkNoFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(
          alignedPtr, layout, /*includeAligned=*/false, /*includeShadow=*/false),
      "aligned alloca accepted while excluded");
  checkNoFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(shadowPtr, layout),
      "shadow alloca accepted by default");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(
          shadowPtr, layout, /*includeAligned=*/true, /*includeShadow=*/true),
      shadow, 8, "shadow alloca rejected while included");
  checkNoFrameOffset(
      notdec::bin2llvm::resolveNativeFrameConstantOffset(otherPtr, layout),
      "non-frame alloca accepted");
  checkNoFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(
          alignedPtrInt, layout,
          /*includeAligned=*/false, /*includeShadow=*/false),
      "excluded aligned alloca accepted on integer path");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(
          alignedPtrInt, layout,
          /*includeAligned=*/true, /*includeShadow=*/false),
      aligned, 4, "included aligned alloca rejected on integer path");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(extremeMax,
                                                                layout),
      frame, i64Max, "INT64_MAX constant offset mismatch");
  checkNoFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(overflowAdd,
                                                                layout),
      "integer add overflow accepted");
  checkFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(extremeMin,
                                                                layout),
      frame, i64Min, "INT64_MIN constant offset mismatch");
  checkNoFrameOffset(
      notdec::bin2llvm::resolveNativeFrameIntegerConstantOffset(overflowSub,
                                                                layout),
      "integer sub overflow accepted");
  ok &= !llvm::verifyFunction(*function, &llvm::errs());
  if (!ok) {
    std::cerr << "native frame constant offset resolution failed\n";
    module.print(llvm::errs(), nullptr);
  }
  return ok;
}

bool testNativeFrameUtilsEscapeAndDerivedAllocas() {
  bool ok = true;
  auto check = [&](bool condition, llvm::StringRef message) {
    if (!condition) {
      std::cerr << message.str() << "\n";
      ok = false;
    }
  };

  {
    llvm::LLVMContext context;
    llvm::Module module("frame-utils-escape-options", context);
    module.setDataLayout("e-p:64:64");
    llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *i64Ty = llvm::Type::getInt64Ty(context);
    llvm::FunctionCallee keep = module.getOrInsertFunction(
        "notdec.register.native_frame.keep",
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrTy}, false));
    llvm::FunctionCallee callsiteSp = module.getOrInsertFunction(
        "notdec.register.callsite_sp.i64",
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Ty}, false));
    auto *fnType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *function = llvm::Function::Create(
        fnType, llvm::GlobalValue::InternalLinkage, "escape_options", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i8Ty = builder.getInt8Ty();
    llvm::AllocaInst *frame =
        builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                             "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *slot =
        builder.CreateInBoundsGEP(i8Ty, frame, {builder.getInt64(8)}, "slot");
    llvm::Value *value = builder.CreateLoad(i64Ty, slot, "value");
    llvm::Value *slot2 =
        builder.CreateInBoundsGEP(i8Ty, frame, {builder.getInt64(16)}, "slot2");
    builder.CreateStore(value, slot2);

    llvm::AllocaInst *frameICmp =
        builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                             "notdec_stack.native");
    llvm::Value *cmp = builder.CreateICmpEQ(
        frameICmp, llvm::ConstantPointerNull::get(ptrTy));
    (void)cmp;

    llvm::AllocaInst *frameCallsiteSp =
        builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                             "notdec_stack.native");
    llvm::Value *spInt = builder.CreatePtrToInt(frameCallsiteSp, i64Ty);
    builder.CreateCall(callsiteSp, {spInt});
    builder.CreateRetVoid();

    check(!notdec::bin2llvm::nativeFrameEscapes(*frame),
          "non-escaping frame reported as escaping");
    check(!notdec::bin2llvm::nativeFrameEscapes(
              *frame, {/*AllowICmp=*/false, /*AllowCallsiteSpHelper=*/false}),
          "non-escaping frame reported as escaping with strict options");
    check(!notdec::bin2llvm::nativeFrameEscapes(*frameICmp),
          "ICmp-only frame reported as escaping by default");
    check(notdec::bin2llvm::nativeFrameEscapes(
              *frameICmp, {/*AllowICmp=*/false, /*AllowCallsiteSpHelper=*/true}),
          "ICmp-only frame accepted while ICmp disallowed");
    check(!notdec::bin2llvm::nativeFrameEscapes(*frameCallsiteSp),
          "callsite_sp-only frame reported as escaping by default");
    check(notdec::bin2llvm::nativeFrameEscapes(
              *frameCallsiteSp,
              {/*AllowICmp=*/true, /*AllowCallsiteSpHelper=*/false}),
          "callsite_sp-only frame accepted while helper disallowed");

    notdec::bin2llvm::NativeFrameEscapeInfo none =
        notdec::bin2llvm::computeNativeFrameEscapeInfo(
            *frame, module.getDataLayout());
    check(!none.Escapes && !none.HasSafeLowBound && none.SafeLowBound == 0,
          "non-escaping frame escape info mismatch");
    check(!llvm::verifyFunction(*function, &llvm::errs()),
          "escape options IR invalid");
  }

  {
    llvm::LLVMContext context;
    llvm::Module module("frame-utils-escape-offsets", context);
    module.setDataLayout("e-p:64:64");
    llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *i8Ty = llvm::Type::getInt8Ty(context);
    llvm::Type *i64Ty = llvm::Type::getInt64Ty(context);
    llvm::FunctionCallee escape = module.getOrInsertFunction(
        "escape_frame",
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrTy}, false));

    auto *fnType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *function = llvm::Function::Create(
        fnType, llvm::GlobalValue::InternalLinkage, "constant_escape", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame =
        builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                             "notdec_stack.native");
    llvm::Value *slot =
        builder.CreateInBoundsGEP(i8Ty, frame, {builder.getInt64(24)}, "slot");
    builder.CreateCall(escape, {slot});
    llvm::AllocaInst *zeroFrame =
        builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                             "notdec_stack.native");
    builder.CreateCall(escape, {zeroFrame});
    builder.CreateRetVoid();

    check(notdec::bin2llvm::nativeFrameEscapes(*frame),
          "constant-offset escaped frame not detected");
    notdec::bin2llvm::NativeFrameEscapeInfo info =
        notdec::bin2llvm::computeNativeFrameEscapeInfo(
            *frame, module.getDataLayout());
    check(info.Escapes && info.HasSafeLowBound && info.SafeLowBound == 24,
          "safe low bound mismatch for offset-24 escape");
    notdec::bin2llvm::NativeFrameEscapeInfo zeroInfo =
        notdec::bin2llvm::computeNativeFrameEscapeInfo(
            *zeroFrame, module.getDataLayout());
    check(zeroInfo.Escapes && !zeroInfo.HasSafeLowBound,
          "offset-0 escape must not produce safe low bound");
    check(!llvm::verifyFunction(*function, &llvm::errs()),
          "constant escape IR invalid");

    auto *dynFnType = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                              {i64Ty}, false);
    llvm::Function *dynFunction = llvm::Function::Create(
        dynFnType, llvm::GlobalValue::InternalLinkage, "dynamic_escape", module);
    llvm::BasicBlock *dynEntry =
        llvm::BasicBlock::Create(context, "entry", dynFunction);
    llvm::IRBuilder<> dynBuilder(dynEntry);
    llvm::AllocaInst *dynFrame =
        dynBuilder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                                "notdec_stack.native");
    llvm::Value *dynSlot = dynBuilder.CreateInBoundsGEP(
        i8Ty, dynFrame, {dynFunction->getArg(0)}, "dyn.slot");
    dynBuilder.CreateCall(escape, {dynSlot});
    dynBuilder.CreateRetVoid();
    notdec::bin2llvm::NativeFrameEscapeInfo dynInfo =
        notdec::bin2llvm::computeNativeFrameEscapeInfo(
            *dynFrame, module.getDataLayout());
    check(dynInfo.Escapes && !dynInfo.HasSafeLowBound,
          "dynamic-offset escape must not produce safe low bound");
    check(!llvm::verifyFunction(*dynFunction, &llvm::errs()),
          "dynamic escape IR invalid");
    (void)i64Ty;
  }

  {
    llvm::LLVMContext context;
    llvm::Module module("frame-utils-derived", context);
    module.setDataLayout("e-p:64:64");
    llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *i8Ty = llvm::Type::getInt8Ty(context);
    llvm::Type *i64Ty = llvm::Type::getInt64Ty(context);
    auto *fnType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *function = llvm::Function::Create(
        fnType, llvm::GlobalValue::InternalLinkage, "derived", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frameA =
        builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                             "notdec_stack.native");
    llvm::AllocaInst *frameB =
        builder.CreateAlloca(llvm::ArrayType::get(i8Ty, 64), nullptr,
                             "notdec_stack.aligned");
    llvm::Value *gepA =
        builder.CreateInBoundsGEP(i8Ty, frameA, {builder.getInt64(16)}, "gep.a");
    llvm::Value *gepB =
        builder.CreateInBoundsGEP(i8Ty, frameB, {builder.getInt64(8)}, "gep.b");
    llvm::Value *selected =
        builder.CreateSelect(builder.getInt1(true), gepA, gepB, "selected");

    llvm::SmallVector<llvm::AllocaInst *, 8> derived;
    check(notdec::bin2llvm::collectDerivedNativeFrameAllocas(selected, derived),
          "derived frame collection failed");
    check(derived.size() == 2 && llvm::is_contained(derived, frameA) &&
              llvm::is_contained(derived, frameB),
          "derived frame allocas mismatch");

    llvm::Value *intA = builder.CreatePtrToInt(gepA, i64Ty);
    llvm::Value *addA = builder.CreateAdd(intA, builder.getInt64(4));
    llvm::Value *roundTrip = builder.CreateIntToPtr(addA, ptrTy);
    llvm::SmallVector<llvm::AllocaInst *, 8> roundTripDerived;
    check(notdec::bin2llvm::collectDerivedNativeFrameAllocas(roundTrip,
                                                             roundTripDerived),
          "derived integer frame collection failed");
    check(roundTripDerived.size() == 1 &&
              roundTripDerived[0] == frameA,
          "derived integer frame allocas mismatch");

    llvm::SmallVector<llvm::AllocaInst *, 8> nullDerived;
    check(notdec::bin2llvm::collectDerivedNativeFrameAllocas(nullptr,
                                                             nullDerived) &&
              nullDerived.empty(),
          "null derived frame collection mismatch");

    llvm::Value *chain = builder.CreatePtrToInt(frameA, i64Ty);
    for (int i = 0; i < 70; ++i) {
      chain = builder.CreateAdd(chain, builder.getInt64(1));
    }
    llvm::SmallVector<llvm::AllocaInst *, 8> budgetDerived;
    check(!notdec::bin2llvm::collectDerivedNativeFrameAllocas(chain,
                                                              budgetDerived),
          "derived frame node budget exhaustion not reported");
    builder.CreateRetVoid();
    check(!llvm::verifyFunction(*function, &llvm::errs()),
          "derived frame IR invalid");
  }

  if (!ok) {
    std::cerr << "native frame escape/derived utilities failed\n";
  }
  return ok;
}

bool testNativeFrameUtilsByteRangesOverlap() {
  bool ok = true;
  auto check = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << message << "\n";
      ok = false;
    }
  };
  const int64_t i64Max = std::numeric_limits<int64_t>::max();
  const int64_t i64Min = std::numeric_limits<int64_t>::min();
  using notdec::bin2llvm::nativeByteRangesOverlap;

  check(!nativeByteRangesOverlap(0, 0, 0, 8), "zero lhs size overlapped");
  check(!nativeByteRangesOverlap(0, 8, 8, 0), "zero rhs size overlapped");
  check(!nativeByteRangesOverlap(0, 0, 0, 0), "zero ranges overlapped");
  check(!nativeByteRangesOverlap(0, 8, 8, 8), "adjacent ranges overlapped");
  check(!nativeByteRangesOverlap(8, 8, 0, 8),
        "reverse-adjacent ranges overlapped");
  check(nativeByteRangesOverlap(0, 8, 7, 1),
        "single-byte tail overlap missed");
  check(nativeByteRangesOverlap(7, 1, 0, 8),
        "single-byte head overlap missed");
  check(nativeByteRangesOverlap(i64Max - 4, 16, i64Max - 2, 8),
        "int64-max near-overflow overlap missed");
  check(nativeByteRangesOverlap(i64Max, 8, i64Max - 1, 2),
        "int64-max boundary overlap missed");
  check(!nativeByteRangesOverlap(i64Max - 4, 4, i64Max, 1),
        "int64-max adjacent ranges overlapped");
  check(nativeByteRangesOverlap(i64Min, 16, i64Min + 8, 8),
        "int64-min negative overlap missed");
  check(!nativeByteRangesOverlap(i64Min, 8, i64Min + 8, 8),
        "int64-min adjacent ranges overlapped");
  check(nativeByteRangesOverlap(i64Min, 8, i64Min + 7, 1),
        "int64-min single-byte overlap missed");
  check(!nativeByteRangesOverlap(i64Min, 8, 0, 8),
        "int64-min range overlapped zero range");
  check(nativeByteRangesOverlap(i64Min,
                                std::numeric_limits<uint64_t>::max(),
                                i64Max - 1, 4),
        "huge uint64 size overlap missed");
  return ok;
}

bool testNativeFrameUtilsCallsiteMapping() {
  bool ok = true;
  auto check = [&](bool condition, const char *message) {
    if (!condition) {
      std::cerr << message << "\n";
      ok = false;
    }
  };
  llvm::LLVMContext context;
  llvm::Module module("frame-utils-callsite", context);
  module.setDataLayout("e-p:64:64");
  llvm::Type *i8Ty = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  auto *fnType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::FunctionCallee callee = module.getOrInsertFunction("callee", fnType);
  llvm::Function *function = llvm::Function::Create(
      fnType, llvm::GlobalValue::InternalLinkage, "callsite_mapping", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  auto attachSpOffset = [&](llvm::CallBase &call, int64_t offset) {
    llvm::Metadata *operand = llvm::ConstantAsMetadata::get(
        llvm::ConstantInt::get(i64Ty, offset));
    call.setMetadata("notdec.callsite_sp_offset",
                     llvm::MDNode::get(context, {operand}));
  };

  llvm::CallInst *normalCall = builder.CreateCall(callee);
  llvm::CallInst *tailCall = builder.CreateCall(callee);
  tailCall->setTailCall(true);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8Ty, 64), nullptr, "notdec_stack.native");
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64Ty);
  llvm::Value *spValue = builder.CreateAdd(frameInt, builder.getInt64(64));
  builder.CreateStore(spValue, rsp);
  llvm::CallInst *analysisOnlyCall = builder.CreateCall(callee);
  llvm::CallInst *metadataCall = builder.CreateCall(callee);
  attachSpOffset(*metadataCall, 32);
  llvm::CallInst *overflowCall = builder.CreateCall(callee);
  attachSpOffset(*overflowCall, std::numeric_limits<int64_t>::max());
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackAddressAnalysis analysis(*function, rsp, "RSP");

  check(!notdec::bin2llvm::readNativeCallsiteSpOffset(*normalCall),
        "absent callsite_sp_offset metadata was read");
  check(notdec::bin2llvm::readNativeCallsiteSpOffset(*metadataCall) ==
            std::optional<int64_t>(32),
        "callsite_sp_offset metadata mismatch");

  auto normal = notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
      *normalCall, 16, 8, false, nullptr);
  check(normal && *normal == 8,
        "non-tail call did not subtract StackShift");
  auto normalWithEntryAnalysis =
      notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
          *normalCall, 16, 8, false, &analysis);
  check(normalWithEntryAnalysis && *normalWithEntryAnalysis == 8,
        "non-NativeFrame analysis state did not fall back to delta");

  auto tail = notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
      *tailCall, 16, 8, false, nullptr);
  check(tail && *tail == 16,
        "tail call wrongly subtracted StackShift");

  auto dynamic = notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
      *metadataCall, 16, 8, true, &analysis);
  check(!dynamic, "dynamic callsite SP returned a stack offset");

  auto analysisOnly =
      notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
          *analysisOnlyCall, 16, 8, false, &analysis);
  check(analysisOnly && *analysisOnly == 72,
        "NativeFrame analysis offset fallback mismatch");

  auto metadata = notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
      *metadataCall, 16, 8, false, &analysis);
  check(metadata && *metadata == 40,
        "callsite_sp_offset metadata did not override analysis");

  auto overflow = notdec::bin2llvm::resolveNativeCallerFrameStackOffset(
      *overflowCall, 16, 8, false, nullptr);
  check(!overflow, "callsite_sp_offset overflow was accepted");

  check(!llvm::verifyFunction(*function, &llvm::errs()),
        "frame utils callsite mapping IR invalid");
  return ok;
}

} // namespace

int main() {
  bool ok = testForwardsReload();
  ok &= testKeepsUnforwardedOutgoingStackArgument();
  ok &= testSkipsEscapedFrame();
  ok &= testPtrToIntEscapedFrameDoesNotForwardAcrossCall();
  ok &= testCrossBlockDoesNotForwardNonRegisterConstantOrOverlappingStore();
  ok &= testCleanupKeepsUseropVectorStoreReadByNarrowLoads();
  ok &= testNativeFrameUtilsAllocaClassification();
  ok &= testNativeFrameUtilsPeelLosslessBitReassembly();
  ok &= testNativeFrameUtilsConstantOffsets();
  ok &= testNativeFrameUtilsEscapeAndDerivedAllocas();
  ok &= testNativeFrameUtilsByteRangesOverlap();
  ok &= testNativeFrameUtilsCallsiteMapping();
  return ok ? 0 : 1;
}
