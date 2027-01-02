#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"
#include "notdec-bin2llvm/passes/stack/NativeStackPadSlot.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include "llvm/ADT/APInt.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <optional>
#include <string>
#include <tuple>
#include <unistd.h>

namespace {

int Failures = 0;

void check(bool condition, const std::string &what) {
  if (!condition) {
    std::cerr << "FAIL: " << what << "\n";
    ++Failures;
  }
}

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

void attachAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "default";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;
  notdec::bin2llvm::NativeAbiParamEntry argument;
  argument.MinSize = 8;
  argument.MaxSize = 8;
  argument.Align = 8;
  argument.MetaType = "uint";
  argument.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  argument.Storage.Name = "RDI";
  abi.Inputs.push_back(argument);
  notdec::bin2llvm::NativeAbiParamEntry stackArgument;
  stackArgument.MinSize = 8;
  stackArgument.MaxSize = 64;
  stackArgument.Align = 8;
  stackArgument.MetaType = "uint";
  stackArgument.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Stack;
  stackArgument.Storage.Space = "stack";
  stackArgument.Storage.Offset = 8;
  abi.Inputs.push_back(stackArgument);
  // ABI 返回寄存器：调用点补位不能把 `push %rax` / `push %rdx` 当成
  // caller-saved 的死值补位。
  for (const char *name : {"RAX", "RDX"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 8;
    output.MaxSize = 8;
    output.Align = 8;
    output.MetaType = "uint";
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);
  }
  // callee-saved 集合：没有它就分不清序言补位和真实保存。
  for (const char *name : {"RBX", "RBP", "R12", "R13", "R14", "R15"}) {
    notdec::bin2llvm::NativeAbiEffect effect;
    effect.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    effect.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    effect.Storage.Name = name;
    abi.Effects.push_back(effect);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

void attachAbiWithRegisterInputs(llvm::Module &module,
                                 llvm::ArrayRef<llvm::StringRef> registerInputs) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "default";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;
  for (llvm::StringRef name : registerInputs) {
    notdec::bin2llvm::NativeAbiParamEntry argument;
    argument.MinSize = 8;
    argument.MaxSize = 8;
    argument.Align = 8;
    argument.MetaType = "uint";
    argument.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    argument.Storage.Name = name.str();
    abi.Inputs.push_back(argument);
  }
  notdec::bin2llvm::NativeAbiParamEntry stackArgument;
  stackArgument.MinSize = 8;
  stackArgument.MaxSize = 64;
  stackArgument.Align = 8;
  stackArgument.MetaType = "uint";
  stackArgument.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Stack;
  stackArgument.Storage.Space = "stack";
  stackArgument.Storage.Offset = 8;
  abi.Inputs.push_back(stackArgument);
  for (const char *name : {"RAX", "RDX"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 8;
    output.MaxSize = 8;
    output.Align = 8;
    output.MetaType = "uint";
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);
  }
  for (const char *name : {"RBX", "RBP", "R12", "R13", "R14", "R15"}) {
    notdec::bin2llvm::NativeAbiEffect effect;
    effect.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    effect.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    effect.Storage.Name = name;
    abi.Effects.push_back(effect);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 被调函数：读 [entry_sp + 8]，即 1 个 8 字节栈参数 -> D = 8。
void buildCallee(llvm::Module &module, llvm::GlobalVariable *rsp) {
  llvm::LLVMContext &context = module.getContext();
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *sp = builder.CreateLoad(builder.getInt64Ty(), rsp);
  llvm::Value *slot = builder.CreateAdd(sp, builder.getInt64(8));
  llvm::Value *pointer = builder.CreateIntToPtr(slot, llvm::PointerType::get(context, 0));
  builder.CreateLoad(builder.getInt64Ty(), pointer);
  builder.CreateRetVoid();
}

// 被调函数：标准帧指针序言 + 通过 RBP 读第 7 个参数。
// push %rbp / mov %rsp,%rbp / mov 16(%rbp), ...
llvm::Function *buildFramePointerCallee(llvm::Module &module,
                                        llvm::GlobalVariable *rsp,
                                        llvm::GlobalVariable *rbp) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fp_callee", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);

  // push %rbp
  llvm::Value *oldRbp = builder.CreateLoad(i64, rbp);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(oldRbp, builder.CreateIntToPtr(sp1, pointerType));
  // mov %rsp, %rbp
  builder.CreateStore(sp1, rbp);
  // mov 16(%rbp), %rax
  llvm::Value *base = builder.CreateLoad(i64, rbp);
  llvm::Value *addr = builder.CreateAdd(base, builder.getInt64(16));
  builder.CreateLoad(i64, builder.CreateIntToPtr(addr, pointerType));
  builder.CreateRetVoid();
  return callee;
}

// 主函数：补位 push(%R10) + 栈参数 push(0) + call + 两次 pop 回收。
// 主函数：补位 push(%R10) + 栈参数 push(0) + call + 两次 pop 回收。
llvm::Function *buildCaller(llvm::Module &module, llvm::GlobalVariable *rsp,
                            llvm::GlobalVariable *r10,
                            llvm::GlobalVariable *r11,
                            llvm::StringRef calleeName = "callee") {
  llvm::LLVMContext &context = module.getContext();
  llvm::FunctionCallee callee = module.getFunction(calleeName);
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();

  // push %r10（补位）
  llvm::Value *padValue = builder.CreateLoad(i64, r10);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(padValue, builder.CreateIntToPtr(sp1, llvm::PointerType::get(context, 0)));
  // push $0（真参数）
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(builder.getInt64(0),
                      builder.CreateIntToPtr(sp2, llvm::PointerType::get(context, 0)));
  builder.CreateCall(callee);
  // pop %r10（先回收参数槽里那个 0；槽里不是 R10 的旧值）
  llvm::Value *sp3 = builder.CreateLoad(i64, rsp);
  llvm::Value *popped =
      builder.CreateLoad(i64, builder.CreateIntToPtr(sp3, llvm::PointerType::get(context, 0)));
  llvm::Value *sp4 = builder.CreateAdd(sp3, builder.getInt64(8));
  builder.CreateStore(sp4, rsp);
  builder.CreateStore(popped, r10);
  // pop %r11（再回收补位槽；槽里是 R10 的旧值，不是 R11 的）
  llvm::Value *sp5 = builder.CreateLoad(i64, rsp);
  llvm::Value *popped2 =
      builder.CreateLoad(i64, builder.CreateIntToPtr(sp5, llvm::PointerType::get(context, 0)));
  llvm::Value *sp6 = builder.CreateAdd(sp5, builder.getInt64(8));
  builder.CreateStore(sp6, rsp);
  builder.CreateStore(popped2, r11);
  builder.CreateRetVoid();
  return caller;
}

void pushRegister(llvm::IRBuilder<> &builder, llvm::GlobalVariable *rsp,
                  llvm::GlobalVariable *reg) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *value = builder.CreateLoad(i64, reg);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(-8));
  builder.CreateStore(next, rsp);
  builder.CreateStore(
      value, builder.CreateIntToPtr(next, llvm::PointerType::get(
                                             builder.getContext(), 0)));
}

void pushConstant(llvm::IRBuilder<> &builder, llvm::GlobalVariable *rsp,
                  uint64_t value) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(-8));
  builder.CreateStore(next, rsp);
  builder.CreateStore(
      builder.getInt64(value),
      builder.CreateIntToPtr(next, llvm::PointerType::get(
                                     builder.getContext(), 0)));
}

// 复用 push 之前的 %sp SSA 值继续计算更低的 outgoing 槽，模拟 lifter 的
// `%4691 = add i64 %RSP5243, -16` 形态。
void pushRegisterFrom(llvm::IRBuilder<> &builder, llvm::GlobalVariable *rsp,
                      llvm::GlobalVariable *reg, llvm::Value *base) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *value = builder.CreateLoad(i64, reg);
  llvm::Value *next = builder.CreateAdd(base, builder.getInt64(-8));
  builder.CreateStore(next, rsp);
  builder.CreateStore(
      value, builder.CreateIntToPtr(next, llvm::PointerType::get(
                                            builder.getContext(), 0)));
}

void popRegister(llvm::IRBuilder<> &builder, llvm::GlobalVariable *rsp,
                 llvm::GlobalVariable *reg) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *popped = builder.CreateLoad(
      i64, builder.CreateIntToPtr(sp, llvm::PointerType::get(
                                          builder.getContext(), 0)));
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(8));
  builder.CreateStore(next, rsp);
  builder.CreateStore(popped, reg);
}

// Os/b2sum::FUN_795c 的 callee-saved push 序列：
// push %rbp; push %r15; push %r14; push %r13; push %r12; push %rbx
void pushFUN795cCalleeSavedPrologue(llvm::IRBuilder<> &builder,
                                    llvm::GlobalVariable *rsp,
                                    llvm::GlobalVariable *rbp,
                                    llvm::GlobalVariable *r15,
                                    llvm::GlobalVariable *r14,
                                    llvm::GlobalVariable *r13,
                                    llvm::GlobalVariable *r12,
                                    llvm::GlobalVariable *rbx) {
  pushRegister(builder, rsp, rbp);
  pushRegister(builder, rsp, r15);
  pushRegister(builder, rsp, r14);
  pushRegister(builder, rsp, r13);
  pushRegister(builder, rsp, r12);
  pushRegister(builder, rsp, rbx);
}

llvm::Function *createEmptyVoidCallee(llvm::Module &module,
                                      llvm::StringRef name) {
  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()),
                              false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(module.getContext(), "entry", callee));
  builder.CreateRetVoid();
  return callee;
}

// Lifter 的窄寄存器写：`notdec.partial_write.i64.i32(@REG, value, 0)`。
void partialWriteLow32(llvm::IRBuilder<> &builder, llvm::GlobalVariable *reg,
                       uint32_t value) {
  llvm::Module *module = builder.GetInsertBlock()->getModule();
  llvm::Function *callee =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          *module, llvm::PointerType::get(builder.getContext(), 0),
          builder.getInt32Ty(), 64, 32);
  builder.CreateCall(callee, {reg, builder.getInt32(value),
                              builder.getInt64(0)});
}

size_t countStoresTo(llvm::Function &function, llvm::GlobalVariable *global) {
  size_t count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    if (store->getPointerOperand()->stripPointerCasts() == global) {
      ++count;
    }
  }
  return count;
}

size_t countLoadsOf(llvm::Function &function, llvm::GlobalVariable *global) {
  size_t count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    if (load->getPointerOperand()->stripPointerCasts() == global) {
      ++count;
    }
  }
  return count;
}

llvm::Function *declareExternalVoid(llvm::Module &module, llvm::StringRef name) {
  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()), false);
  return llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage, name,
                                module);
}

void addStackPointer(llvm::IRBuilder<> &builder, llvm::GlobalVariable *rsp,
                     int64_t amount) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(amount));
  builder.CreateStore(next, rsp);
}

void subtractDynamicStackPointer(llvm::IRBuilder<> &builder,
                                 llvm::GlobalVariable *rsp,
                                 llvm::GlobalVariable *amountRegister) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *amount = builder.CreateLoad(i64, amountRegister);
  llvm::Value *next = builder.CreateSub(sp, amount);
  builder.CreateStore(next, rsp);
}

// 补位 push + 回收 pop 都应被消掉，只剩纯 SP 算术。
void testPadPushAndReclaim() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *caller = buildCaller(module, rsp, r10, r11);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  if (getenv("PAD_TEST_DEBUG") != nullptr) {
    notdec::bin2llvm::printNativeStackPadSlotSummary(summary, llvm::errs());
  }

  check(summary.PadSlotsFound == 1, "one call site needs a pad slot");
  check(summary.PadPushesFound == 1, "the pad slot has a register push");
  check(summary.PadPushesRewritten == 1, "pad push rewritten");
  check(summary.ReclaimLoadsFound == 2, "two pop-shaped reclaims");
  check(summary.ReclaimLoadsRewritten == 2, "both reclaims rewritten");
  check(countLoadsOf(*caller, r10) == 0, "pad push register read removed");
  check(countStoresTo(*caller, r11) == 0, "pad reclaim register write removed");
  check(countStoresTo(*caller, r10) == 0, "argument reclaim register write removed");
  // SP 调整必须全部保留：push 2 次 + pop 2 次 + 每次的 load @RSP。
  check(countStoresTo(*caller, rsp) == 4, "all four SP updates kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "module verifies after the pass");
}

// 序言补位：callee-saved 保存之后、帧分配之前的那条 -8 register push。
void testProloguePad() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRetVoid();

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_pad", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  // push %rbx（callee-saved 真实保存）
  llvm::Value *saved = builder.CreateLoad(i64, rbx);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(saved, builder.CreateIntToPtr(sp1, pointerType));
  // push %rax（序言补位）
  llvm::Value *pad = builder.CreateLoad(i64, rax);
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(pad, builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1, "prologue pad found");
  check(summary.ProloguePadsRewritten == 1, "prologue pad rewritten");
  check(countLoadsOf(*function, rax) == 0, "prologue pad register read removed");
  check(countLoadsOf(*function, rbx) == 1, "callee-saved save kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "module verifies after the prologue rewrite");
}

// 负例 1（vim::FUN_338540）：callee-saved push 后跟独立 `sub $8, %rsp`
// 帧分配，再 `push $0; push %r8; call internal_callee`。调用点栈实参不能被
// 误判成序言补位并删除。
void testProloguePadRejectsSubRspFrameBeforeStackArgs() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-sub-rsp", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  // internal_callee 读取 [RSP+8] 与 [RSP+16]（调用点两个栈实参）。
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "internal_callee", module);
  {
    llvm::BasicBlock *calleeEntry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> calleeBuilder(calleeEntry);
    llvm::Value *sp = calleeBuilder.CreateLoad(i64, rsp);
    (void)calleeBuilder.CreateLoad(
        i64, calleeBuilder.CreateIntToPtr(
                calleeBuilder.CreateAdd(sp, calleeBuilder.getInt64(8)),
                pointerType));
    (void)calleeBuilder.CreateLoad(
        i64, calleeBuilder.CreateIntToPtr(
                calleeBuilder.CreateAdd(sp, calleeBuilder.getInt64(16)),
                pointerType));
    calleeBuilder.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_sub_rsp", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  // sub $8, %rsp（delta=-8，但后面没有配对的 push 槽写入）
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(-8));
  builder.CreateStore(next, rsp);
  pushConstant(builder, rsp, 0);
  pushRegister(builder, rsp, r8);
  builder.CreateCall(callee);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-sub-rsp module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 0,
        "sub-rsp frame allocation ends the prologue push sequence");
  check(summary.ProloguePadsRewritten == 0,
        "no prologue pad push rewritten for sub-rsp case");
  check(countLoadsOf(*function, r8) == 1,
        "push %r8 real stack argument register read kept");
  size_t memoryStores = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() != rsp) {
      ++memoryStores;
    }
  }
  check(memoryStores == 3,
        "callee-saved, push $0 and push %r8 stores all kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-sub-rsp module verifies after the pass");
}

// 负例 2（vim::FUN_e8360）：callee-saved push 后跟多个立即数/寄存器栈实参
// push，最后 `call internal_callee`。真实传出栈实参不能被当成序言补位。
void testProloguePadRejectsImmediateStackArgs() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-immediate-args", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  // internal_callee 读取 [RSP+8] .. [RSP+32]（调用点四个栈实参）。
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "internal_callee", module);
  {
    llvm::BasicBlock *calleeEntry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> calleeBuilder(calleeEntry);
    llvm::Value *sp = calleeBuilder.CreateLoad(i64, rsp);
    for (int64_t offset = 8; offset <= 32; offset += 8) {
      (void)calleeBuilder.CreateLoad(
          i64, calleeBuilder.CreateIntToPtr(
                  calleeBuilder.CreateAdd(sp,
                                          calleeBuilder.getInt64(offset)),
                  pointerType));
    }
    calleeBuilder.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_immediate_args",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  pushConstant(builder, rsp, 0);
  pushConstant(builder, rsp, 1);
  pushRegister(builder, rsp, rsi);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(callee);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-immediate-args module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 0,
        "immediate stack-argument push ends the prologue push sequence");
  check(summary.ProloguePadsRewritten == 0,
        "no prologue pad push rewritten for immediate-args case");
  check(countLoadsOf(*function, rsi) == 1,
        "push %rsi real stack argument register read kept");
  size_t memoryStores = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() != rsp) {
      ++memoryStores;
    }
  }
  check(memoryStores == 5,
        "callee-saved and all four stack-argument push stores kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-immediate-args module verifies after the pass");
}

// 负例 3：callee-saved push 后跟普通内存写，再 `push %rcx; call callee0`。
// 普通内存写表示序言 push 区已结束，后续 push %rcx 不是序言补位。
void testProloguePadRejectsOrdinaryMemoryStore() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-memory-store", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee0 = createEmptyVoidCallee(module, "callee0");
  llvm::GlobalVariable *memory = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "plain_memory");

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_memory_store",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  builder.CreateStore(builder.getInt64(0), memory);
  pushRegister(builder, rsp, rcx);
  builder.CreateCall(callee0);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-memory-store module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 0,
        "ordinary memory store ends the prologue push sequence");
  check(summary.ProloguePadsRewritten == 0,
        "no prologue pad push rewritten for memory-store case");
  check(countStoresTo(*function, memory) == 1, "ordinary memory store kept");
  check(countLoadsOf(*function, rcx) == 1,
        "push %rcx after memory store register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-memory-store module verifies after the pass");
}

// 正例 4：callee-saved push 后跟寄存器间 mov（mov %rdi,%rbx），再
// `push %rax; call callee0`。普通寄存器写不截断序言，补位仍应识别并重写。
void testProloguePadAfterRegisterMove() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-register-move", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);

  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee0 = createEmptyVoidCallee(module, "callee0");

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_register_move",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  // mov %rdi, %rbx（寄存器全局写，不是内存写）
  builder.CreateStore(builder.CreateLoad(i64, rdi), rbx);
  pushRegister(builder, rsp, rax);
  builder.CreateCall(callee0);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-register-move module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "register mov does not hide the prologue pad");
  check(summary.ProloguePadsRewritten == 1,
        "prologue pad after register mov rewritten");
  check(countLoadsOf(*function, rax) == 0,
        "prologue pad register read removed");
  check(countStoresTo(*function, rbx) == 1,
        "register-to-register mov kept");
  check(countLoadsOf(*function, rdi) == 1,
        "register mov source read kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "register-move prologue pad keeps @RSP stack alignment updates");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-register-move module verifies after the pass");
}

// 同寄存器的 push/pop 是真 spill/restore，不能动。
void testSameRegisterSpillKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-spill", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "spill", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *value = builder.CreateLoad(i64, r10);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(value, builder.CreateIntToPtr(sp1, llvm::PointerType::get(context, 0)));
  llvm::Value *sp2 = builder.CreateLoad(i64, rsp);
  llvm::Value *popped =
      builder.CreateLoad(i64, builder.CreateIntToPtr(sp2, llvm::PointerType::get(context, 0)));
  llvm::Value *sp3 = builder.CreateAdd(sp2, builder.getInt64(8));
  builder.CreateStore(sp3, rsp);
  builder.CreateStore(popped, r10);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ReclaimSameRegisterSkipped == 1,
        "same-register pop is treated as a real restore");
  check(summary.ReclaimLoadsRewritten == 0, "real restore is not rewritten");
  check(countStoresTo(*function, r10) == 1, "register write kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "module verifies after the pass");
}

// 统计模式不改 IR。
void testStatisticsOnly() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-stats", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *caller = buildCaller(module, rsp, r10, r11);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = false;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadSlotsFound == 1, "statistics still see the pad slot");
  check(summary.PadPushesRewritten == 0, "statistics mode does not rewrite");
  check(countLoadsOf(*caller, r10) == 1, "IR unchanged in statistics mode");
}

// 栈顶局部变量重载：`mov rdi,[rsp]` 形态的 load 不是补位/参数回收。
// 调用点 D=0 时它不在任何 outgoing 区，必须保留，否则该寄存器在调用后
// 失去定义，会被 register summary 误判成 callee 的返回槽。
void testStackTopLocalReloadKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-local-reload", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  // callee0：没有栈参数，D = 0。
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "local_reload", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  // 栈顶局部变量：直接写在当前 SP 上，没有任何 SP 调整。
  llvm::Value *value = builder.CreateLoad(i64, rax);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  builder.CreateStore(value, builder.CreateIntToPtr(sp0, pointerType));
  builder.CreateCall(callee);
  // 调用后重载到 R11：被误删的 `mov rdi,[rsp]` 形态。
  llvm::Value *sp1 = builder.CreateLoad(i64, rsp);
  llvm::Value *reloaded =
      builder.CreateLoad(i64, builder.CreateIntToPtr(sp1, pointerType));
  builder.CreateStore(reloaded, r11);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ReclaimLoadsFound == 1, "the reload is still a raw candidate");
  check(summary.ReclaimLoadsRewritten == 0,
        "stack-top local reload is not a pad pop");
  check(summary.ReclaimNonOutgoingKept == 1,
        "kept because the slot is outside the outgoing region");
  check(countStoresTo(*caller, r11) == 1, "register write stays");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "module verifies after the pass");
}

// 正例 1：callee-saved 保存后的 lifter helper 不能截断序言扫描。
// `push %rcx` 的补位与尾声 `pop %rdx` 必须成对消除。
void testProloguePadAfterLifterHelper() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-helper", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRetVoid();

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_helper_pad", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  // push %rbx（callee-saved 真实保存）
  pushRegister(builder, rsp, rbx);
  // xor %edi,%edi 提升出的 helper，旧实现会在这里提前 return。
  partialWriteLow32(builder, rdi, 0);
  // push %rcx（序言补位）
  pushRegister(builder, rsp, rcx);
  builder.CreateCall(callee);
  // pop %rdx（回收补位槽）+ pop %rbx（真实 restore）
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "helper call does not hide the prologue pad");
  check(summary.ProloguePadsRewritten == 1, "prologue pad rewritten");
  check(summary.ReclaimLoadsRewritten == 1,
        "prologue pad epilogue pop rewritten");
  check(summary.PairUnmarkedPushes == 0,
        "prologue pad push stays paired with its pop");
  check(countLoadsOf(*function, rcx) == 0, "pad register read removed");
  check(countStoresTo(*function, rdx) == 0, "pad pop register write removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "helper prologue module verifies after the pass");
}

// 正例 2：`push %rdx` 后尾声 `pop %rax`。异寄存器且 RAX 在尾声未被覆写时，
// 只要补位寄存器 RDX 在序言补位前没有局部写入，就按补位对安全消除。
void testProloguePadDifferentRegisterEpilogue() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-other-reg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRetVoid();

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_other_reg", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rdx);
  builder.CreateCall(callee);
  popRegister(builder, rsp, rax);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1, "other-register prologue pad found");
  check(summary.ProloguePadsRewritten == 1,
        "other-register prologue pad rewritten");
  check(summary.ReclaimLoadsRewritten == 1,
        "other-register epilogue pop rewritten");
  check(countLoadsOf(*function, rdx) == 0, "pad register read removed");
  check(countStoresTo(*function, rax) == 0, "pop register write removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "other-register prologue module verifies after the pass");
}

// 负例 1：`push %rcx` / `pop %rdx`，但 ret 前读 @RDX，pop 值不是死值。
// 拒绝 pop 后成对定点必须撤销序言 push。
void testProloguePadEpilogueRegReadKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-reg-read", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRetVoid();

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_reg_read", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rcx);
  builder.CreateCall(callee);
  popRegister(builder, rsp, rdx);
  // pop 出来的 RDX 在 ret 前还要用：不能当死值删掉。
  builder.CreateStore(builder.CreateLoad(i64, rdx), rdi);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1, "prologue pad still found");
  check(summary.ReclaimLoadsRewritten == 0,
        "pop feeding a live register read is kept");
  check(summary.ProloguePadsRewritten == 0,
        "kept pop forces the paired prologue push to stay");
  check(summary.PairUnmarkedPushes == 1,
        "pair fixpoint unmarks the push whose pop is kept");
  check(countLoadsOf(*function, rcx) == 1, "pad push register read stays");
  check(countStoresTo(*function, rdx) == 1, "pop register write stays");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "live-register epilogue module verifies after the pass");
}

// 负例 2：`push %rax` / `pop %rax`，同寄存器且 RAX 是 ABI 返回寄存器，
// 尾声未覆写：可能是真实保存返回值再弹回，保守拒绝。
void testProloguePadSameReturnRegisterKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-return-reg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRetVoid();

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_return_reg", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rax);
  builder.CreateCall(callee);
  popRegister(builder, rsp, rax);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1, "return-register pad still found");
  check(summary.ReclaimLoadsRewritten == 0,
        "same return-register pop is kept conservatively");
  check(summary.ProloguePadsRewritten == 0,
        "same return-register push stays paired");
  check(summary.PairUnmarkedPushes == 1,
        "pair fixpoint unmarks the return-register push");
  check(countLoadsOf(*function, rax) == 1, "return-register read stays");
  check(countStoresTo(*function, rax) == 1, "return-register write stays");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "return-register module verifies after the pass");
}

// 负例 3：`mov (%rsp), %rdx` 形态的栈顶 load 没有 `@RSP += 8`，
// 不是 pop，必须和序言 push 一起保留。
void testProloguePadEpilogueLocalReloadKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-local-reload", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  calleeBuilder.CreateRetVoid();

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_local_reload", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rcx);
  builder.CreateCall(callee);
  // mov (%rsp),%rdx：只读栈顶，没有 pop 的 SP 回收。
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *reloaded =
      builder.CreateLoad(i64, builder.CreateIntToPtr(sp, pointerType));
  builder.CreateStore(reloaded, rdx);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1, "local-reload pad still found");
  check(summary.ReclaimLoadsFound == 1, "local reload is a raw candidate");
  check(summary.ReclaimLoadsRewritten == 0,
        "stack-top load without RSP+8 is not a pop");
  check(summary.ProloguePadsRewritten == 0,
        "local reload keeps the associated prologue push");
  check(summary.PairUnmarkedPushes == 1,
        "pair fixpoint unmarks the push behind a local reload");
  check(countLoadsOf(*function, rcx) == 1, "pad register read stays");
  check(countStoresTo(*function, rdx) == 1, "local reload write stays");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "local-reload prologue module verifies after the pass");
}

// D=16（两个栈参数、没有补位槽）：outgoing 区仍然要登记，
// 两次 pop 都按死值回收；不能因为 D%16!=8 就放弃整个区域。
void testOutgoingArgSlotReclaim() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-outgoing-args", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  // callee16：读 [entry_sp+8] 和 [entry_sp+16]，D = 16。
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee16", module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Type *i64 = calleeBuilder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *calleeSp = calleeBuilder.CreateLoad(i64, rsp);
  llvm::Value *arg0 = calleeBuilder.CreateAdd(calleeSp, calleeBuilder.getInt64(8));
  llvm::Value *arg1 = calleeBuilder.CreateAdd(calleeSp, calleeBuilder.getInt64(16));
  calleeBuilder.CreateLoad(i64, calleeBuilder.CreateIntToPtr(arg0, pointerType));
  calleeBuilder.CreateLoad(i64, calleeBuilder.CreateIntToPtr(arg1, pointerType));
  calleeBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "outgoing_args", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  // push 0x11（arg1），push 0x22（arg0）：D=16，没有补位槽。
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(builder.getInt64(0x11),
                      builder.CreateIntToPtr(sp1, pointerType));
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(builder.getInt64(0x22),
                      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(callee);
  // 回收两个参数槽。
  for (llvm::GlobalVariable *target : {r10, r11}) {
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *popped =
        builder.CreateLoad(i64, builder.CreateIntToPtr(sp, pointerType));
    llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(8));
    builder.CreateStore(next, rsp);
    builder.CreateStore(popped, target);
  }
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ReclaimLoadsFound == 2, "both arg-slot reloads are candidates");
  check(summary.ReclaimLoadsRewritten == 2,
        "outgoing arg slots are still reclaimed without a pad slot");
  check(summary.ReclaimNonOutgoingKept == 0,
        "arg slots are inside the outgoing region");
  check(countStoresTo(*caller, r10) == 0, "arg reclaim register write removed");
  check(countStoresTo(*caller, r11) == 0, "arg reclaim register write removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "module verifies after the pass");
}


// 补位 push 在前驱块、call 在合并块：push 必须按 CFG 到达定义找到。
void testCrossBlockPad() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-cross-block", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "cross_block", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateBr(callBlock);
  builder.SetInsertPoint(callBlock);
  builder.CreateCall(module.getFunction("callee"));
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, r10);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesFound == 1, "cross-block pad push found");
  check(summary.PadPushesCrossBlock == 1, "pad push counted as cross-block");
  check(summary.PadPushesRewritten == 1, "cross-block pad push rewritten");
  check(summary.ReclaimLoadsRewritten == 2, "cross-block reclaims rewritten");
  check(countLoadsOf(*caller, r10) == 0, "cross-block pad read removed");
  check(countStoresTo(*caller, r10) == 0, "cross-block pad write removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "cross-block module verifies");
}

// 两个前驱各推一个不同的补位寄存器，合并块里只有一个 call。
void testSharedPadDefs() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-shared", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "shared_defs", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", caller);
  llvm::BasicBlock *right = llvm::BasicBlock::Create(context, "right", caller);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(true), left, right);
  builder.SetInsertPoint(left);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateBr(join);
  builder.SetInsertPoint(right);
  pushRegister(builder, rsp, r9);
  pushConstant(builder, rsp, 0);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  builder.CreateCall(module.getFunction("callee"));
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, r10);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesFound == 2, "both shared pad pushes found");
  check(summary.PadPushesSharedDefs == 1, "shared pad defs counted");
  check(summary.PadPushesRewritten == 2, "both shared pad pushes rewritten");
  check(summary.ReclaimLoadsRewritten == 2, "shared reclaims rewritten");
  check(countLoadsOf(*caller, r10) == 0, "shared pad read removed");
  check(countStoresTo(*caller, r10) == 0, "shared pad write removed");
  check(!llvm::verifyModule(module, &llvm::errs()), "shared module verifies");
}

// 补位 push 和回收 pop 同寄存器：仍然是补位，必须一起删。
void testSameRegisterPadPop() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-same-reg-pad", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "same_reg_pad", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, r10);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1, "same-register pad push rewritten");
  check(summary.ReclaimLoadsRewritten == 2, "same-register pad pop rewritten");
  check(summary.ReclaimSameRegisterSkipped == 0,
        "pad push is not treated as a spill");
  check(countLoadsOf(*caller, r10) == 0, "pad read removed");
  check(countStoresTo(*caller, r10) == 0, "pad write removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "same-register pad module verifies");
}

// 同一地址上，补位 pair 后面还有一个真正的 push/pop：后者必须保留。
void testRealSaveAtReusedAddress() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-reused", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "reused", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, r10);
  // 同一个地址上的真实 save/restore。
  pushRegister(builder, rsp, r10);
  popRegister(builder, rsp, r10);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1, "pad push rewritten");
  check(summary.ReclaimLoadsRewritten == 2, "pad reclaims rewritten");
  check(summary.ReclaimSameRegisterSkipped == 1, "real save/restore kept");
  check(countLoadsOf(*caller, r10) == 1, "real save read kept");
  check(countStoresTo(*caller, r10) == 1, "real restore write kept");
  check(!llvm::verifyModule(module, &llvm::errs()), "reused module verifies");
}


// 帧指针 callee：phase 0 先折 RBP load，D 才能看到 RBP+16 的第 7 个参数。
void testFramePointerCalleePad() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-frame-pointer", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildFramePointerCallee(module, rsp, rbp);
  llvm::Function *caller = buildCaller(module, rsp, r10, r11, "fp_callee");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  auto fold = notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(fold.LoadsFolded >= 1, "frame pointer load was not folded");
  check(summary.PadPushesFound == 1, "frame pointer callee pad found");
  check(summary.PadPushesRewritten == 1, "frame pointer callee pad rewritten");
  check(summary.ReclaimLoadsRewritten == 2,
        "frame pointer callee reclaims rewritten");
  check(countLoadsOf(*caller, r10) == 0, "frame pointer pad read removed");
  check(countStoresTo(*caller, r10) == 0, "frame pointer pad write removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "frame pointer module verifies");
}

// Rewrite=false 仍做 phase 0 归一化，但不改写 pad。
void testFramePointerFoldInStatisticsMode() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-frame-pointer-stats", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildFramePointerCallee(module, rsp, rbp);
  llvm::Function *caller = buildCaller(module, rsp, r10, r11, "fp_callee");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = false;
  auto fold = notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(fold.LoadsFolded >= 1,
        "statistics mode still folds frame pointer loads");
  check(summary.PadPushesFound == 1, "statistics mode sees the pad");
  check(summary.PadPushesRewritten == 0, "statistics mode does not rewrite pad");
  check(countLoadsOf(*caller, r10) == 1,
        "statistics mode leaves the pad push in place");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "frame pointer statistics module verifies");
}

// 非 x86-64 SysV 的 ABI 直接整体跳过。
void testUnsupportedAbiSkipped() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-unsupported-abi", context);
  (void)createRegisterGlobal(module, "ESP");
  (void)createRegisterGlobal(module, "EAX");

  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__cdecl";
  abi.StackPointerRegister = "ESP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 4;
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);

  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module);
  check(summary.SkippedUnsupportedAbi == 1, "i386 ABI is skipped");
  check(summary.FunctionsSeen == 0, "unsupported ABI does not scan functions");
}

// Case A：callee 把 RBP 当普通指针寄存器用（`mov rbp,rdi; mov rsi,[rbp+0x60]`），
// 另一条路径上 `lea rbp,[rsp-0x20]` 只是本地地址、之后也没有访存。
// phase 0 因为有两个 setter 折不动，但两条 RBP 值都读不进栈实参区，
// 所以不能把 callee 标成 Incomplete（旧实现只看"有没有 SP 派生值写进 RBP"，
// 会整函数跳过）。
void testScratchRbpIsNotIncomplete() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-scratch-rbp", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "scratch_rbp", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);

  // mov rbp,rdi：RBP 变成调用者传进来的普通指针。
  llvm::Value *argument = builder.CreateLoad(i64, rbp);
  builder.CreateStore(argument, rbp);
  llvm::Value *condition = builder.CreateICmpEQ(argument, builder.getInt64(0));
  llvm::BasicBlock *heapPath =
      llvm::BasicBlock::Create(context, "heap_path", callee);
  llvm::BasicBlock *localPath =
      llvm::BasicBlock::Create(context, "local_path", callee);
  builder.CreateCondBr(condition, heapPath, localPath);

  // 堆路径：mov rsi,[rbp+0x60] + 读第 7 个参数（entry_sp+8 -> D = 8）。
  builder.SetInsertPoint(heapPath);
  llvm::Value *base = builder.CreateLoad(i64, rbp);
  builder.CreateLoad(i64, builder.CreateIntToPtr(
                              builder.CreateAdd(base, builder.getInt64(96)),
                              pointerType));
  llvm::Value *stackSlot =
      builder.CreateAdd(builder.CreateLoad(i64, rsp), builder.getInt64(8));
  builder.CreateLoad(i64, builder.CreateIntToPtr(stackSlot, pointerType));
  builder.CreateRetVoid();

  // 本地路径：lea rbp,[rsp-0x20]，之后只把 RBP 当值搬走，不访存。
  builder.SetInsertPoint(localPath);
  llvm::Value *local =
      builder.CreateAdd(builder.CreateLoad(i64, rsp), builder.getInt64(-32));
  builder.CreateStore(local, rbp);
  builder.CreateStore(builder.CreateLoad(i64, rbp), rax);
  builder.CreateRetVoid();

  llvm::Function *caller = buildCaller(module, rsp, r10, r11, "scratch_rbp");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "scratch-rbp module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.SkippedIncompleteStackInputs == 0,
        "scratch RBP use does not mark the callee incomplete");
  check(summary.PadPushesRewritten == 1, "scratch RBP callee pad rewritten");
  check(countLoadsOf(*caller, r10) == 0, "scratch RBP pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "scratch-rbp module verifies after the pass");
}

// Case B：真帧指针序言（`mov rbp,rsp`）+ 另一个栈派生 setter，phase 0 折不动。
// 通过 RBP 读到 entry_sp+8，说明 D 不完整，必须保守跳过。
void testUnfoldedFramePointerStaysIncomplete() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-unfolded-frame-pointer", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "unfolded_fp", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);

  // push rbp / mov rbp,rsp
  llvm::Value *savedRbp = builder.CreateLoad(i64, rbp);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(savedRbp, builder.CreateIntToPtr(sp1, pointerType));
  builder.CreateStore(sp1, rbp);
  llvm::BasicBlock *framePath =
      llvm::BasicBlock::Create(context, "frame_path", callee);
  llvm::BasicBlock *otherPath =
      llvm::BasicBlock::Create(context, "other_path", callee);
  builder.CreateCondBr(builder.CreateICmpEQ(savedRbp, builder.getInt64(0)),
                       framePath, otherPath);

  // 帧指针路径：mov 16(%rbp) -> entry_sp+8，而且这条访问解析不出来。
  builder.SetInsertPoint(framePath);
  builder.CreateLoad(
      i64, builder.CreateIntToPtr(
               builder.CreateAdd(builder.CreateLoad(i64, rbp),
                                 builder.getInt64(16)),
               pointerType));
  builder.CreateRetVoid();

  // 另一条路径：lea rbp,[rsp-0x20]（第二个 setter，phase 0 因此放弃折叠）。
  builder.SetInsertPoint(otherPath);
  builder.CreateStore(
      builder.CreateAdd(builder.CreateLoad(i64, rsp), builder.getInt64(-32)),
      rbp);
  builder.CreateRetVoid();

  llvm::Function *caller = buildCaller(module, rsp, r10, r11, "unfolded_fp");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "unfolded-frame-pointer module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.SkippedIncompleteStackInputs == 1,
        "unfolded frame pointer stays incomplete");
  check(summary.PadPushesRewritten == 0,
        "unknown callee stack inputs are not rewritten");
  check(countLoadsOf(*caller, r10) == 1, "pad push register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "unfolded-frame-pointer module verifies after the pass");
}

// Case C：纯尾调用 thunk（寄存器重排后 jmp）。thunk 自己不读栈，但目标读
// 1 个栈参数，所以 thunk 的 D 也是 8，调用点的补位 push 必须被改写。
// 顺便串两层 thunk，验证传递不动点。
void testTailCallThunkStackInputs() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-tail-thunk", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  buildCallee(module, rsp); // "callee"：读 entry_sp+8 -> D = 8

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  auto buildThunk = [&](llvm::StringRef name, llvm::StringRef target) {
    llvm::Function *thunk = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", thunk);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i64 = builder.getInt64Ty();
    // mov rax,rdi / mov rdi,rsi / mov rsi,rax（不碰 RSP）
    llvm::Value *first = builder.CreateLoad(i64, rdi);
    builder.CreateStore(first, rax);
    llvm::Value *second = builder.CreateLoad(i64, rsi);
    builder.CreateStore(second, rdi);
    builder.CreateStore(first, rsi);
    llvm::CallInst *call = builder.CreateCall(module.getFunction(target));
    call->setTailCall(true);
    builder.CreateRetVoid();
    return thunk;
  };
  buildThunk("thunk_inner", "callee");
  buildThunk("thunk_outer", "thunk_inner");

  llvm::Function *caller =
      buildCaller(module, rsp, r10, r11, "thunk_outer");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "thunk module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.SkippedIncompleteStackInputs == 0,
        "thunk is not marked incomplete");
  // 三个调用点都说 D=8（thunk_outer->thunk_inner、thunk_inner->callee、
  // caller->thunk_outer），但只有 caller 那个有真的 push 形态。
  check(summary.PadSlotsFound == 3, "all three calls with D=8 see a pad slot");
  check(summary.PadPushesFound == 1, "only the caller has a pad push");
  check(summary.PadPushesRewritten == 1,
        "thunk caller pad push rewritten through the tail-call chain");
  check(countLoadsOf(*caller, r10) == 0,
        "thunk pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "thunk module verifies after the pass");
}

// 正例 1：动态 alloca 打乱 SP 后，标准外部调用 clobber R11，随后 push R11
// 只是调用点补位；回收侧是 add $32, %rsp。
void testClobberedPadDynamicAlloca() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-dynamic", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_dynamic", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  subtractDynamicStackPointer(builder, rsp, rax);
  builder.CreateCall(extSetup);
  llvm::Value *prePushSP = builder.CreateLoad(builder.getInt64Ty(), rsp);
  llvm::Value *afterPad = builder.CreateAdd(prePushSP, builder.getInt64(-8));
  llvm::Value *afterArg0 = builder.CreateAdd(prePushSP, builder.getInt64(-16));
  llvm::Value *afterArg1 = builder.CreateAdd(prePushSP, builder.getInt64(-24));
  pushRegisterFrom(builder, rsp, r11, prePushSP);
  pushRegisterFrom(builder, rsp, r9, afterPad);
  pushRegisterFrom(builder, rsp, rax, afterArg0);
  pushRegisterFrom(builder, rsp, rax, afterArg1);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 32);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "clobbered dynamic-alloca module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesFound == 1,
        "dynamic-alloca call site has one clobbered pad push");
  check(summary.ClobberedPadPushesRewritten == 1,
        "dynamic-alloca clobbered pad push rewritten");
  check(countLoadsOf(*caller, r11) == 0,
        "dynamic-alloca clobbered pad register read removed");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "dynamic-alloca @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "clobbered dynamic-alloca module verifies after the pass");
}

// 正例 2：跨块调用后 pop %rdx; pop %rcx 回收，RCX 在两条后继路径上都被
// 全宽覆写，因此 -8 槽上的 load 是死回收 load。
void testClobberedPadCrossBlockPop() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-cross-block", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_cross_block", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call_bb", caller);
  llvm::BasicBlock *reclaimBlock =
      llvm::BasicBlock::Create(context, "reclaim_bb", caller);
  llvm::BasicBlock *overwriteA =
      llvm::BasicBlock::Create(context, "overwrite_a", caller);
  llvm::BasicBlock *overwriteB =
      llvm::BasicBlock::Create(context, "overwrite_b", caller);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateBr(callBlock);

  builder.SetInsertPoint(callBlock);
  builder.CreateCall(snprintf);
  builder.CreateBr(reclaimBlock);

  builder.SetInsertPoint(reclaimBlock);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rcx);
  builder.CreateCondBr(builder.getInt1(false), overwriteA, overwriteB);

  for (llvm::BasicBlock *block : {overwriteA, overwriteB}) {
    builder.SetInsertPoint(block);
    builder.CreateStore(builder.getInt64(1), rcx);
    builder.CreateRetVoid();
  }

  check(!llvm::verifyModule(module, &llvm::errs()),
        "clobbered cross-block module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesFound == 1,
        "cross-block call site finds one clobbered pad push");
  check(summary.ClobberedPadPushesRewritten == 1,
        "cross-block clobbered pad push rewritten");
  check(countLoadsOf(*caller, r8) == 0,
        "cross-block clobbered pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "clobbered cross-block module verifies after the pass");
}

// 负例 1：外部调用之后局部写入 @R8，再 push %r8：不是纯 clobber。
void testClobberedPadLocalWriteKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-local-write", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_local_write", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  builder.CreateStore(builder.getInt64(42), r8);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "locally written register is not a clobbered pad push");
  check(countLoadsOf(*caller, r8) == 1,
        "locally written register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "local-write module verifies after the pass");
}

// 负例 2：只有内部函数调用：可能是 -fipa-ra 跨内部调用保留的值。
void testClobberedPadInternalCallKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-internal", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  attachAbi(module);
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *internalHelper = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "internal_helper", module);
  llvm::BasicBlock *helperEntry =
      llvm::BasicBlock::Create(context, "entry", internalHelper);
  {
    llvm::IRBuilder<> helperBuilder(helperEntry);
    helperBuilder.CreateRetVoid();
  }
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_internal", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(internalHelper);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "internal call is not a pure external clobber");
  check(countLoadsOf(*caller, r10) == 1,
        "internal-call register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "internal-call module verifies after the pass");
}

// 负例 3：ABI 返回寄存器 RAX 和 callee-saved RBX 都不是补位候选。
void testClobberedPadWrongRegisterClassKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-register-class", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);

  auto build = [&](llvm::StringRef name,
                   llvm::GlobalVariable *reg) -> llvm::Function * {
    llvm::Function *function = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, reg);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(snprintf);
    addStackPointer(builder, rsp, 16);
    builder.CreateRetVoid();
    return function;
  };
  llvm::Function *pushRax = build("clobber_push_rax", rax);
  llvm::Function *pushRbx = build("clobber_push_rbx", rbx);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "return/callee-saved registers are not clobbered pad candidates");
  check(countLoadsOf(*pushRax, rax) == 1, "RAX pad register read is kept");
  check(countLoadsOf(*pushRbx, rbx) == 1, "RBX pad register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "register-class module verifies after the pass");
}

// 负例 4a：pop %rcx 之后又读 @RCX，回收值不是死值。
void testClobberedPadPopRegisterReadKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-pop-read", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_pop_read", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rcx);
  (void)builder.CreateLoad(builder.getInt64Ty(), rcx);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "read-after-pop reclaim is not dead");
  check(countLoadsOf(*caller, r8) == 1,
        "pad read before a live pop reclaim is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "read-after-pop module verifies after the pass");
}

// 负例 4b：循环回边在 load 之后的后缀写 @R10，反向扫描必须拒绝。
void testClobberedPadLoopBackedgeWriteKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-loop-write", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_loop_write", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", caller);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  builder.CreateBr(loop);

  builder.SetInsertPoint(loop);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateStore(builder.getInt64(7), r10);
  builder.CreateCondBr(builder.getInt1(false), loop, exit);

  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "loop-backedge register write blocks clobbered pad rewrite");
  check(countLoadsOf(*caller, r10) == 1,
        "loop-backedge register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "loop-backedge module verifies after the pass");
}

// 正例 3：pop %rcx 后条件分支，一条路径覆写 @RCX，另一条再分支为
// call @free（FixedArgs=1，不读 RCX）+ ret 与直接 ret；两种出口都说明
// pop 出来的 RCX 是死值。
void testClobberedPadPopDeadViaKnownExternAndRet() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-extern-ret", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  llvm::Function *freeFn = declareExternalVoid(module, "free");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_extern_ret", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *reclaim =
      llvm::BasicBlock::Create(context, "reclaim", caller);
  llvm::BasicBlock *overwrite =
      llvm::BasicBlock::Create(context, "overwrite", caller);
  llvm::BasicBlock *fork = llvm::BasicBlock::Create(context, "fork", caller);
  llvm::BasicBlock *freeBlock =
      llvm::BasicBlock::Create(context, "free_bb", caller);
  llvm::BasicBlock *retBlock =
      llvm::BasicBlock::Create(context, "ret_bb", caller);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  builder.CreateBr(reclaim);

  builder.SetInsertPoint(reclaim);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rcx);
  builder.CreateCondBr(builder.getInt1(false), overwrite, fork);

  builder.SetInsertPoint(overwrite);
  builder.CreateStore(builder.getInt64(1), rcx);
  builder.CreateRetVoid();

  builder.SetInsertPoint(fork);
  builder.CreateCondBr(builder.getInt1(false), freeBlock, retBlock);

  builder.SetInsertPoint(freeBlock);
  builder.CreateCall(freeFn);
  builder.CreateRetVoid();

  builder.SetInsertPoint(retBlock);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "known extern call and ret both kill the popped register");
  check(countLoadsOf(*caller, r8) == 0,
        "clobbered pad register read removed via known extern and ret");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "extern-and-ret module verifies after the pass");
}

// 负例 5：pop %rcx 后直接调用未知外部原型；未知 callee 可能读 RCX，
// 不能按 clobber 处理。
void testClobberedPadPopLiveIntoUnknownExternKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-unknown-extern", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  llvm::Function *unknownExt = declareExternalVoid(module, "unknown_ext");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_unknown_extern",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rcx);
  builder.CreateCall(unknownExt);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "unknown external call may read the popped register");
  check(countLoadsOf(*caller, r8) == 1,
        "unknown-extern clobbered pad register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "unknown-extern module verifies after the pass");
}

// 负例 6：outgoing 区 -8 地址经 `and ..., -32` 写入 @RDI 后调用
// __snprintf_chk；同一 IntToPtr 地址还以整数形式逃逸。补位槽可能被 callee
// 读到，且非低 8 位的 and 掩码不能证明地址仍指向补位槽。
void testClobberedPadOutgoingAndEscapeKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-outgoing-escape", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "clobber_outgoing_escape",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::PointerType *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *prePushSP = builder.CreateLoad(i64, rsp);
  llvm::Value *afterPad = builder.CreateAdd(prePushSP, builder.getInt64(-8));
  llvm::Value *padAddress = builder.CreateIntToPtr(afterPad, pointerType);
  // 补位槽地址先以整数形式逃逸到 RDI 实参。
  builder.CreateStore(builder.CreatePtrToInt(padAddress, i64), rdi);
  builder.CreateStore(afterPad, rsp);
  builder.CreateStore(builder.CreateLoad(i64, r11), padAddress);
  // outgoing 区：-8 地址按 -32 对齐后写进 RDI 实参。
  llvm::Value *aligned = builder.CreateAnd(afterPad, builder.getInt64(-32));
  builder.CreateStore(aligned, rdi);
  // 再压一个 outgoing 实参，使调用点 delta 为 -16。
  llvm::Value *afterArg = builder.CreateAdd(afterPad, builder.getInt64(-8));
  builder.CreateStore(afterArg, rsp);
  builder.CreateStore(
      builder.CreateLoad(i64, r9),
      builder.CreateIntToPtr(afterArg, pointerType));
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "escaped outgoing pad address blocks clobbered pad rewrite");
  check(countLoadsOf(*caller, r11) == 1,
        "outgoing-and-escape pad register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "outgoing-and-escape module verifies after the pass");
}

// fp80 测试构造：动态 alloca 后同一条 CSE load @R10 被两条 push 共用，
// 中间夹 lea %rbp->%r9；第二条 push 后 store i80 [rsp]，call 后 pop %rcx /
// pop %rsi，RCX 经 partial_write 0+32 全宽覆写，RSI 全宽覆写。
llvm::Function *buildFp80Caller(llvm::Module &module,
                                llvm::GlobalVariable *rsp,
                                llvm::GlobalVariable *r10,
                                llvm::GlobalVariable *rcx,
                                llvm::GlobalVariable *rsi,
                                llvm::GlobalVariable *rax,
                                llvm::GlobalVariable *r9,
                                llvm::GlobalVariable *rbp,
                                bool observedBetween) {
  llvm::LLVMContext &context = module.getContext();
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fp80_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::PointerType *pointerType = llvm::PointerType::get(context, 0);
  subtractDynamicStackPointer(builder, rsp, rax);
  builder.CreateCall(module.getFunction("ext_setup"));
  llvm::Value *shared = builder.CreateLoad(i64, r10);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
  if (observedBetween) {
    llvm::Value *extra =
        builder.CreateLoad(i64, builder.CreateIntToPtr(sp1, pointerType));
    builder.CreateStore(extra, rax);
  }
  llvm::Value *rbpValue = builder.CreateLoad(i64, rbp);
  llvm::Value *lea = builder.CreateAdd(rbpValue, builder.getInt64(-1020));
  builder.CreateStore(lea, r9);
  llvm::Value *sp1b = builder.CreateLoad(i64, rsp);
  llvm::Value *sp2 = builder.CreateAdd(sp1b, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
  auto *i80 = llvm::IntegerType::get(context, 80);
  builder.CreateStore(llvm::ConstantInt::get(i80, 1),
                      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(module.getFunction("__snprintf_chk"));
  popRegister(builder, rsp, rcx);
  popRegister(builder, rsp, rsi);
  partialWriteLow32(builder, rcx, 0);
  {
    llvm::Function *callee =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
            module, pointerType, builder.getInt32Ty(), 64, 32);
    builder.CreateCall(callee, {rcx, builder.getInt32(0),
                                builder.getInt64(32)});
  }
  builder.CreateStore(builder.getInt64(1), rsi);
  builder.CreateRetVoid();
  return caller;
}

size_t countI80Stores(llvm::Function &function) {
  size_t count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getValueOperand()->getType()->isIntegerTy(80)) {
      ++count;
    }
  }
  return count;
}

// ---------------------------------------------------------------------------
// wave3 新增形态正/负例（known-D / long double 2×push / clobber 摘要透传）
// ---------------------------------------------------------------------------

void partialWrite32At(llvm::IRBuilder<> &builder, llvm::GlobalVariable *reg,
                      uint32_t value, int64_t offset) {
  llvm::Module *module = builder.GetInsertBlock()->getModule();
  llvm::Function *callee =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          *module, llvm::PointerType::get(builder.getContext(), 0),
          builder.getInt32Ty(), 64, 32);
  builder.CreateCall(callee, {reg, builder.getInt32(value),
                              builder.getInt64(offset)});
}

size_t countLongDoubleStores(llvm::Function &function) {
  size_t count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    llvm::Type *type = store->getValueOperand()->getType();
    if (type->isIntegerTy(80) || type->isX86_FP80Ty()) {
      ++count;
    }
  }
  return count;
}

// 读 entry_sp+8 起 bytes 个字节栈参数的内部 callee（D = bytes）。
llvm::Function *buildCalleeWithStackBytes(llvm::Module &module,
                                          llvm::GlobalVariable *rsp,
                                          llvm::StringRef name,
                                          int64_t bytes) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  for (int64_t offset = 8; offset < 8 + bytes; offset += 8) {
    llvm::Value *address = builder.CreateAdd(sp, builder.getInt64(offset));
    builder.CreateLoad(i64, builder.CreateIntToPtr(address, pointerType));
  }
  builder.CreateRetVoid();
  return callee;
}

llvm::Function *getOrDeclareExternalVoid(llvm::Module &module,
                                         llvm::StringRef name) {
  if (llvm::Function *function = module.getFunction(name)) {
    return function;
  }
  return declareExternalVoid(module, name);
}

// MayExternalClobber 助手：一条返回路径调标准外部函数（会 clobber
// caller-saved 寄存器），另一条干净返回。
llvm::Function *buildMayClobberHelper(llvm::Module &module,
                                      llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *clobber =
      llvm::BasicBlock::Create(context, "clobber", function);
  llvm::BasicBlock *clean =
      llvm::BasicBlock::Create(context, "clean", function);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(true), clobber, clean);
  builder.SetInsertPoint(clobber);
  builder.CreateCall(getOrDeclareExternalVoid(module, "__printf_chk"));
  builder.CreateBr(join);
  builder.SetInsertPoint(clean);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  builder.CreateRetVoid();
  return function;
}

// MustExternalClobber 助手：调标准外部函数后直接返回。
llvm::Function *buildMustClobberHelper(llvm::Module &module,
                                       llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(getOrDeclareExternalVoid(module, "__printf_chk"));
  builder.CreateRetVoid();
  return function;
}

// MustExternalClobber 助手（带栈 canary 校验写 @RDX）：调 __printf_chk
// （原型 MaxReturnRegisters<=1，满足 RDX 的外部 clobber 规则）后做
// `sub saved_canary, fs:0x28` 写回 @RDX，条件分支一侧返回、另一侧
// 调 __stack_chk_fail。
llvm::Function *buildMustClobberCanaryHelper(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *fsOffset, llvm::GlobalVariable *rdx,
    llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check = llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *retBlock =
      llvm::BasicBlock::Create(context, "ret_bb", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail_bb", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  builder.CreateCall(getOrDeclareExternalVoid(module, "__printf_chk"));
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::Value *saved = builder.CreateLoad(
      i64, builder.CreateIntToPtr(
               builder.CreateAdd(builder.CreateLoad(i64, rsp),
                                 builder.getInt64(-8)),
               pointerType));
  llvm::Value *tls = builder.CreateLoad(
      i64, builder.CreateIntToPtr(
               builder.CreateAdd(builder.CreateLoad(i64, fsOffset),
                                 builder.getInt64(40)),
               pointerType));
  llvm::Value *diff = builder.CreateSub(saved, tls);
  builder.CreateStore(diff, rdx);
  builder.CreateCondBr(builder.CreateICmpEQ(diff, builder.getInt64(0)),
                       retBlock, failBlock);

  builder.SetInsertPoint(retBlock);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(getOrDeclareExternalVoid(module, "__stack_chk_fail"));
  builder.CreateUnreachable();
  return function;
}

// 正例：动态 alloca 后块内已知 D=24 的内部调用点补位（入口未定义的
// 非 callee-saved、非 ABI 输入的 caller-saved 寄存器 push %r11），
// 不依赖 clobber 证据即可消除。
void testKnownDCallsitePadDynamicAlloca() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-known-d-dynamic", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  llvm::Function *callee24 =
      buildCalleeWithStackBytes(module, rsp, "callee24", 24);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "known_d_dynamic", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  subtractDynamicStackPointer(builder, rsp, rax);
  pushRegister(builder, rsp, r11);
  pushRegister(builder, rsp, r8);
  pushRegister(builder, rsp, r9);
  pushRegister(builder, rsp, r10);
  builder.CreateCall(callee24);
  addStackPointer(builder, rsp, 32);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "known-D module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "known-D in-block pad push rewritten without clobber evidence");
  check(countLoadsOf(*caller, r11) == 0, "known-D pad register read removed");
  check(countLoadsOf(*caller, r8) == 1, "stack argument push kept");
  check(countLoadsOf(*caller, r9) == 1, "stack argument push kept");
  check(countLoadsOf(*caller, r10) == 1, "stack argument push kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "known-D @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "known-D module verifies after the pass");
}

// 正例：16B long double 的 2×push + store i80（共享同一条 load @R8）+
// 连续调用复用槽 + pop %rbx 后两条 partial_write 全宽覆写。
void testLongDoubleTwoPushSharedLoad() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-long-double", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  attachAbi(module);
  llvm::Function *adjust =
      buildCalleeWithStackBytes(module, rsp, "adjust_value", 16);
  llvm::Function *sprintfChk = declareExternalVoid(module, "__sprintf_chk");
  llvm::Function *strlenFn = declareExternalVoid(module, "strlen");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "long_double", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *shared = builder.CreateLoad(i64, r8);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateStore(
      llvm::ConstantInt::get(context, llvm::APInt(80, 0x1234)),
      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(adjust);
  // 同一 16B 槽复用：再次写 i80 后调 __sprintf_chk 与 strlen，最后回收。
  llvm::Value *sp3 = builder.CreateLoad(i64, rsp);
  builder.CreateStore(
      llvm::ConstantInt::get(context, llvm::APInt(80, 0x5678)),
      builder.CreateIntToPtr(sp3, pointerType));
  builder.CreateCall(sprintfChk);
  builder.CreateCall(strlenFn);
  popRegister(builder, rsp, rbx);
  partialWrite32At(builder, rbx, 0, 0);
  partialWrite32At(builder, rbx, 0, 32);
  popRegister(builder, rsp, r12);
  partialWrite32At(builder, r12, 0xffffffffu, 0);
  partialWrite32At(builder, r12, 0xffffffffu, 32);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "both long-double allocation pushes rewritten");
  check(countLoadsOf(*caller, r8) == 0,
        "shared long-double allocation load removed");
  check(countLongDoubleStores(*caller) == 2,
        "i80 stores to the long double slot are kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "long-double @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double module verifies after the pass");
}

// 负例：2×push 之间读了 [-16, 0) 槽，保守保留。
void testLongDoubleIntermediateReadKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-long-double-read", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  attachAbi(module);
  llvm::Function *sprintfChk = declareExternalVoid(module, "__sprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "long_double_read", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *shared = builder.CreateLoad(i64, r8);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
  // push1 与 push2 之间读槽：形态被污染。
  builder.CreateStore(
      builder.CreateLoad(i64, builder.CreateIntToPtr(sp1, pointerType)),
      rax);
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateStore(
      llvm::ConstantInt::get(context, llvm::APInt(80, 0x1234)),
      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(sprintfChk);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "intermediate slot read blocks long-double rewrite");
  check(countLoadsOf(*caller, r8) == 1,
        "long-double allocation load kept after intermediate read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double-read module verifies after the pass");
}

// 负例：store i80 不在 -16（先把 SP 加回 -8 再写），保守保留。
void testLongDoubleWrongOffsetKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-long-double-offset", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  attachAbi(module);
  llvm::Function *sprintfChk = declareExternalVoid(module, "__sprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "long_double_offset",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *shared = builder.CreateLoad(i64, r8);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
  llvm::Value *spBack = builder.CreateAdd(sp2, builder.getInt64(8));
  builder.CreateStore(spBack, rsp);
  builder.CreateStore(
      llvm::ConstantInt::get(context, llvm::APInt(80, 0x1234)),
      builder.CreateIntToPtr(spBack, pointerType));
  builder.CreateCall(sprintfChk);
  addStackPointer(builder, rsp, 8);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "i80 store away from -16 blocks long-double rewrite");
  check(countLoadsOf(*caller, r8) == 1,
        "long-double allocation load kept at the wrong offset");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double-offset module verifies after the pass");
}

// 正例：内部 callee 的 MustExternalClobber（含栈 canary 校验写 RDX）+
// push %rdx + call __printf_chk 形态被消除。
void testMustClobberCanaryRdxPush() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-must-canary-rdx", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  attachAbi(module);
  llvm::Function *mustCanary = buildMustClobberCanaryHelper(
      module, rsp, fsOffset, rdx, "must_canary");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "must_canary_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(mustCanary);
  pushRegister(builder, rsp, rdx);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "must-canary module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "canary-checked Must clobber makes the RDX pad push dead");
  check(countLoadsOf(*caller, rdx) == 0, "RDX pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "must-canary module verifies after the pass");
}

// 正例：内部 callee 的 MayExternalClobber 同块直连 push %rsi +
// call version_etc + call exit（noreturn 省略回收）。
void testMayClobberSameBlockNoreturn() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-may-rsi-noreturn", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  attachAbi(module);
  llvm::Function *mayHelper = buildMayClobberHelper(module, "may_helper");
  llvm::Function *versionEtc = declareExternalVoid(module, "version_etc");
  llvm::Function *exitFn = declareExternalVoid(module, "exit");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "may_rsi_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(mayHelper);
  pushRegister(builder, rsp, rsi);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(versionEtc);
  builder.CreateCall(exitFn);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "may-clobber module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "same-block May clobber plus noreturn tail removes the pad push");
  check(countLoadsOf(*caller, rsi) == 0, "RSI pad register read removed");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "noreturn tail keeps the @RSP updates");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "may-clobber module verifies after the pass");
}

// 负例：MayExternalClobber 经条件分支后才 push %rsi（防
// discriminated-union 返回寄存器误杀），保守保留。
void testMayClobberCrossBlockKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-may-rsi-cross-block", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  attachAbi(module);
  llvm::Function *mayHelper = buildMayClobberHelper(module, "may_helper");
  llvm::Function *versionEtc = declareExternalVoid(module, "version_etc");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "may_cross_block", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *pushBlock =
      llvm::BasicBlock::Create(context, "push_bb", caller);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit_bb", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(mayHelper);
  builder.CreateCondBr(builder.getInt1(true), pushBlock, exitBlock);
  builder.SetInsertPoint(pushBlock);
  pushRegister(builder, rsp, rsi);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(versionEtc);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();
  builder.SetInsertPoint(exitBlock);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "cross-block May clobber does not justify the pad push");
  check(countLoadsOf(*caller, rsi) == 1,
        "cross-block May pad register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "may-cross-block module verifies after the pass");
}

// 正例：Preserves 叶函数穿透 + R11 入口未定义路径 + 跨 0-stack-arg
// 内部调用延迟回收 pop %rax; pop %rdx。
void testPreservesLeafR11DelayedReclaim() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-r11-preserves", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  attachAbi(module);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *leaf = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "leaf_preserves", module);
  {
    llvm::IRBuilder<> leafBuilder(
        llvm::BasicBlock::Create(context, "entry", leaf));
    leafBuilder.CreateRetVoid();
  }
  llvm::Function *mustHelper = buildMustClobberHelper(module, "must_helper");
  llvm::Function *zero0 =
      buildCalleeWithStackBytes(module, rsp, "zero_stack_arg", 0);
  llvm::Function *sprintfChk = declareExternalVoid(module, "__sprintf_chk");

  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "r11_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *leafBlock =
      llvm::BasicBlock::Create(context, "leaf_bb", caller);
  llvm::BasicBlock *fork = llvm::BasicBlock::Create(context, "fork", caller);
  llvm::BasicBlock *mustBlock =
      llvm::BasicBlock::Create(context, "must_bb", caller);
  llvm::BasicBlock *pushBlock =
      llvm::BasicBlock::Create(context, "push_bb", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(true), leafBlock, fork);
  builder.SetInsertPoint(leafBlock);
  builder.CreateCall(leaf);
  builder.CreateBr(pushBlock);
  builder.SetInsertPoint(fork);
  builder.CreateCondBr(builder.getInt1(true), mustBlock, pushBlock);
  builder.SetInsertPoint(mustBlock);
  builder.CreateCall(mustHelper);
  builder.CreateBr(pushBlock);
  builder.SetInsertPoint(pushBlock);
  pushRegister(builder, rsp, r11);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(sprintfChk);
  builder.CreateCall(zero0);
  popRegister(builder, rsp, rax);
  popRegister(builder, rsp, rdx);
  builder.CreateStore(builder.getInt64(0), rdx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "preserves-leaf module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "Preserves leaf plus entry R11 path still proves the pad push dead");
  check(countLoadsOf(*caller, r11) == 0, "R11 pad register read removed");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "delayed reclaim @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "preserves-leaf module verifies after the pass");
}

// 负例 a：callee-saved pop %rbx 在 ret 前未被本地全宽覆写，保守拒绝。
void testCalleeSavedPopWithoutOverwriteKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-pop", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee_saved_pop", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "callee-saved pop without a local overwrite is not a dead reclaim");
  check(countLoadsOf(*caller, r8) == 1,
        "pad push behind a live callee-saved pop is kept");
  check(countStoresTo(*caller, rbx) == 1, "callee-saved pop write is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "callee-saved-pop module verifies after the pass");
}

// 负例 b：未知外部调用后的 push %rdx（原型未知时可能返回 128 位
// {RAX, RDX}），保守拒绝。
void testUnknownExternalRdxPushKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-unknown-rdx", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  attachAbi(module);
  llvm::Function *unknownExt = declareExternalVoid(module, "unknown_ext_rdx");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "unknown_rdx_push", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(unknownExt);
  pushRegister(builder, rsp, rdx);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "unknown external callee may return RDX in a 128-bit result");
  check(countLoadsOf(*caller, rdx) == 1,
        "RDX pad push after an unknown external call is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "unknown-rdx module verifies after the pass");
}

// 正例：同一全局槽被无关调用点的 pop 复用时，第二处 load 的到达定义
// 不含第一处 padStore，不应误拒绝第一处补位。
void testSlotReuseUnrelatedPopDoesNotBlock() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-reuse-unrelated-pop", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "slot_reuse", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rcx);
  builder.CreateStore(builder.getInt64(7), rcx);
  pushRegister(builder, rsp, r9);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, r11);
  builder.CreateStore(builder.getInt64(7), r11);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "slot-reuse module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "unrelated pop at the reused slot does not block either pad push");
  check(countLoadsOf(*caller, r8) == 0, "first reused-slot pad read removed");
  check(countLoadsOf(*caller, r9) == 0, "second reused-slot pad read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "slot-reuse module verifies after the pass");
}

// MustExternalClobber 助手（紧邻加载写 + 前向替换形态）：调 __printf_chk
// 后 `store %saved_canary, @RDX; %diff = sub %saved_canary, %fs_canary;
// store %diff, @RDX`，条件分支一侧返回、另一侧调 __stack_chk_fail。
// 与 buildMustClobberCanaryHelper 的区别：没有 load @RDX，sub 直接使用
// %saved_canary（early instcombine 前向替换 store 的值）。
llvm::Function *buildMustClobberCanaryForwardedHelper(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *fsOffset, llvm::GlobalVariable *rdx,
    llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *check = llvm::BasicBlock::Create(context, "check", function);
  llvm::BasicBlock *retBlock =
      llvm::BasicBlock::Create(context, "ret_bb", function);
  llvm::BasicBlock *failBlock =
      llvm::BasicBlock::Create(context, "fail_bb", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  builder.CreateCall(getOrDeclareExternalVoid(module, "__printf_chk"));
  builder.CreateBr(check);

  builder.SetInsertPoint(check);
  llvm::Value *saved = builder.CreateLoad(
      i64, builder.CreateIntToPtr(
               builder.CreateAdd(builder.CreateLoad(i64, rsp),
                                 builder.getInt64(-8)),
               pointerType));
  llvm::Value *tls = builder.CreateLoad(
      i64, builder.CreateIntToPtr(
               builder.CreateAdd(builder.CreateLoad(i64, fsOffset),
                                 builder.getInt64(40)),
               pointerType));
  builder.CreateStore(saved, rdx);
  llvm::Value *diff = builder.CreateSub(saved, tls);
  builder.CreateStore(diff, rdx);
  builder.CreateCondBr(builder.CreateICmpEQ(diff, builder.getInt64(0)),
                       retBlock, failBlock);

  builder.SetInsertPoint(retBlock);
  builder.CreateRetVoid();
  builder.SetInsertPoint(failBlock);
  builder.CreateCall(getOrDeclareExternalVoid(module, "__stack_chk_fail"));
  builder.CreateUnreachable();
  return function;
}

// 正例：紧邻加载写（前向替换形态）的 canary 校验写不阻断 RDX 的
// MustExternalClobber，push %rdx 补位被消除。
void testMustClobberCanaryForwardedRdxPush() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-must-canary-forwarded-rdx", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *fsOffset = createRegisterGlobal(module, "FS_OFFSET");
  attachAbi(module);
  llvm::Function *mustCanary = buildMustClobberCanaryForwardedHelper(
      module, rsp, fsOffset, rdx, "must_canary_forwarded");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "must_canary_fwd_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(mustCanary);
  pushRegister(builder, rsp, rdx);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "must-canary-forwarded module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "forwarded saved-canary check write does not block the RDX pad");
  check(countLoadsOf(*caller, rdx) == 0, "RDX pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "must-canary-forwarded module verifies after the pass");
}

// MustOverwriteBeforeRead 助手：先全宽覆写 @RAX/@RDX 再调 fwrite_unlocked；
// readsBeforeWrite 时先读 @RAX/@RDX 再覆写，不满足 MustOverwrite 规格。
llvm::Function *buildMustOverwriteHelper(
    llvm::Module &module, llvm::GlobalVariable *rax,
    llvm::GlobalVariable *rdx, llvm::StringRef name,
    bool readsBeforeWrite) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  if (readsBeforeWrite) {
    (void)builder.CreateLoad(i64, rax);
    (void)builder.CreateLoad(i64, rdx);
  }
  builder.CreateStore(builder.getInt64(0), rax);
  builder.CreateStore(builder.getInt64(0), rdx);
  builder.CreateCall(getOrDeclareExternalVoid(module, "fwrite_unlocked"));
  builder.CreateRetVoid();
  return function;
}

// MustOverwrite 形态的 caller：ext_setup 后 push %r11（补位）+ push %rax
// （真实栈参）+ call __sprintf_chk + pop %rax + pop %rdx，最后分支到
// 调用内部 callee 的块。pop %rdx 恰好回收补位槽，其目标寄存器只能靠
// callee 的 MustOverwriteBeforeRead 判死。
llvm::Function *buildMustOverwriteCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rax, llvm::GlobalVariable *rdx,
    llvm::GlobalVariable *r11, llvm::Function *internalCallee,
    llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call_bb", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(declareExternalVoid(module, "ext_setup"));
  pushRegister(builder, rsp, r11);
  pushRegister(builder, rsp, rax);
  builder.CreateCall(declareExternalVoid(module, "__sprintf_chk"));
  popRegister(builder, rsp, rax);
  popRegister(builder, rsp, rdx);
  builder.CreateBr(callBlock);
  builder.SetInsertPoint(callBlock);
  builder.CreateCall(internalCallee);
  builder.CreateRetVoid();
  return caller;
}

// 正例：内部 callee 在读 @RAX/@RDX 前全宽覆写，pop %rdx 的值判死，
// 补位 push %r11 被消除，真实栈参 push %rax 保留。
void testMustOverwriteInternalCallRemovesR11Pad() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-must-overwrite", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  llvm::Function *internal = buildMustOverwriteHelper(
      module, rax, rdx, "must_overwrite_internal", false);
  llvm::Function *caller = buildMustOverwriteCaller(
      module, rsp, rax, rdx, r11, internal, "must_overwrite_caller");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "must-overwrite module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "MustOverwrite internal call makes the R11 pad push dead");
  check(countLoadsOf(*caller, r11) == 0, "R11 pad register read removed");
  check(countLoadsOf(*caller, rax) == 1, "real RAX stack argument push kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "must-overwrite module verifies after the pass");
}

// 负例：内部 callee 在覆写 @RAX/@RDX 之前先读了它们，不满足
// MustOverwriteBeforeRead，caller 保守保留补位 push %r11。
void testMustOverwriteReadFirstKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-must-overwrite-read-first", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  llvm::Function *internal = buildMustOverwriteHelper(
      module, rax, rdx, "read_first_internal", true);
  llvm::Function *caller = buildMustOverwriteCaller(
      module, rsp, rax, rdx, r11, internal, "read_first_caller");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "read-first module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "read-before-overwrite internal call keeps the R11 pad push");
  check(countLoadsOf(*caller, r11) == 1, "R11 pad register read kept");
  check(countLoadsOf(*caller, rax) == 1, "real RAX stack argument push kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "read-first module verifies after the pass");
}

// 正例：long double 的 2×push 前面已有两条真实栈参 push
// （prePush1Delta = -16），调用后一条 add $32 一次性整体回收时，
// 只消除长双倍的两个分配 push，真实栈参 push 与全部 @RSP 更新保留。
void testLongDoublePrepushedExtraReclaim() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-long-double-prepushed", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  attachAbi(module);
  llvm::Function *snprintfChk = declareExternalVoid(module, "__snprintf_chk");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "long_double_prepushed",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushConstant(builder, rsp, 111);
  pushConstant(builder, rsp, 222);
  llvm::Value *shared = builder.CreateLoad(i64, r8);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateStore(
      llvm::ConstantInt::get(context, llvm::APInt(80, 0x1234)),
      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(snprintfChk);
  addStackPointer(builder, rsp, 32);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double prepushed module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "prepushed long-double allocation pushes rewritten by add reclaim");
  check(countLoadsOf(*caller, r8) == 0,
        "long-double allocation load removed");
  check(countLongDoubleStores(*caller) == 1,
        "i80 store to the long double slot is kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "all @RSP updates including the add $32 reclaim are preserved");
  size_t realArgPushes = 0;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (constant != nullptr &&
        (constant->getZExtValue() == 111 || constant->getZExtValue() == 222)) {
      ++realArgPushes;
    }
  }
  check(realArgPushes == 2, "real stack argument pushes are kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double prepushed module verifies after the pass");
}

// 正例：回收 pop %r14/pop %r15 已被成对定点判为 Rewrite（其后无本地
// 全宽覆写、直接返回），long double 的 2×push 复用该结论被消除。
void testLongDoublePopRecordRewriteReclaim() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-long-double-pop-rewrite", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  attachAbi(module);
  llvm::Function *adjust = buildCalleeWithStackBytes(
      module, rsp, "adjust16_pop_rewrite", 16);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "long_double_pop_rewrite",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *shared = builder.CreateLoad(i64, r8);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateStore(
      llvm::ConstantInt::get(context, llvm::APInt(80, 0x1234)),
      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(adjust);
  popRegister(builder, rsp, r14);
  popRegister(builder, rsp, r15);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double pop-rewrite module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "PopRecord Rewrite pops let the long-double pushes be rewritten");
  check(summary.ReclaimLoadsRewritten == 2,
        "callee-saved reclaim pops rewritten by the pair fixpoint");
  check(countLoadsOf(*caller, r8) == 0,
        "long-double allocation load removed");
  check(countLongDoubleStores(*caller) == 1,
        "i80 store to the long double slot is kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "long-double @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "long-double pop-rewrite module verifies after the pass");
}

// 正例 1：fp80 双 push 消除（共享 CSE load 批量擦除）。
void testClobberedFp80DoublePushEliminated() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fp80", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  attachAbi(module);
  (void)declareExternalVoid(module, "ext_setup");
  (void)declareExternalVoid(module, "__snprintf_chk");
  llvm::Function *caller =
      buildFp80Caller(module, rsp, r10, rcx, rsi, rax, r9, rbp, false);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80 module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "fp80 double push rewritten");
  check(countLoadsOf(*caller, r10) == 0,
        "fp80 shared CSE register read removed");
  check(countI80Stores(*caller) == 1, "fp80 i80 store kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "fp80 @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80 module verifies after the pass");
}

// 负例 1：两条 push 之间存在对补位槽的额外 load，必须保守拒绝。
void testFp80DoublePushObservedBeforeFpStoreKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fp80-observed", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  attachAbi(module);
  (void)declareExternalVoid(module, "ext_setup");
  (void)declareExternalVoid(module, "__snprintf_chk");
  llvm::Function *caller =
      buildFp80Caller(module, rsp, r10, rcx, rsi, rax, r9, rbp, true);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "observed fp80 slot is not a clobbered pad");
  check(countLoadsOf(*caller, r10) == 1,
        "observed fp80 shared register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-observed module verifies after the pass");
}

// 正例 2：wrapper 在全部返回路径上调用外部 fwrite（一条路径后调内部函数），
// 调用者在其后 push %r10 可按 MustCallExternal 消除。
void testClobberedPadInternalMustCallExternal() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-mustcall", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  attachAbi(module);
  llvm::Function *fwriteFn = declareExternalVoid(module, "fwrite");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *internalHelper = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "trivial_helper", module);
  {
    llvm::BasicBlock *helperEntry =
        llvm::BasicBlock::Create(context, "entry", internalHelper);
    llvm::IRBuilder<> helperBuilder(helperEntry);
    helperBuilder.CreateRetVoid();
  }
  llvm::Function *wrapper = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "ext_wrapper", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", wrapper);
    llvm::BasicBlock *pathA =
        llvm::BasicBlock::Create(context, "path_a", wrapper);
    llvm::BasicBlock *pathB =
        llvm::BasicBlock::Create(context, "path_b", wrapper);
    llvm::BasicBlock *join =
        llvm::BasicBlock::Create(context, "join", wrapper);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCondBr(builder.getInt1(false), pathA, pathB);
    builder.SetInsertPoint(pathA);
    builder.CreateCall(fwriteFn);
    builder.CreateBr(join);
    builder.SetInsertPoint(pathB);
    builder.CreateCall(fwriteFn);
    builder.CreateCall(internalHelper);
    builder.CreateBr(join);
    builder.SetInsertPoint(join);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "mustcall_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", caller);
  llvm::BasicBlock *right = llvm::BasicBlock::Create(context, "right", caller);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", caller);
  {
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(wrapper);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCondBr(builder.getInt1(false), left, right);
    builder.SetInsertPoint(left);
    (void)builder.CreateSelect(builder.getInt1(false), builder.getInt64(1),
                               builder.getInt64(2));
    builder.CreateBr(join);
    builder.SetInsertPoint(right);
    builder.CreateBr(join);
    builder.SetInsertPoint(join);
    builder.CreateCall(snprintf);
    addStackPointer(builder, rsp, 16);
    builder.CreateRetVoid();
  }

  check(!llvm::verifyModule(module, &llvm::errs()),
        "mustcall module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "must-call-external internal callee clobbers pad register");
  check(countLoadsOf(*caller, r10) == 0,
        "mustcall clobbered pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "mustcall module verifies after the pass");
}

// 负例 2：maybe_ext 只有一条分支调 fwrite，另一分支直接 ret，不得命中
// Must 摘要。wave3 后 partial 只给 MayExternalClobber，而 May 仅在与
// load @REG 同块直连时可用（见 testMayClobberSameBlockNoreturn 正例），
// 故这里把 push 放到后继块，仍应保守保留。
void testClobberedPadInternalPartialExternalKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-partial-ext", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  attachAbi(module);
  llvm::Function *fwriteFn = declareExternalVoid(module, "fwrite");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *maybeExt = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "maybe_ext", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", maybeExt);
    llvm::BasicBlock *pathA =
        llvm::BasicBlock::Create(context, "path_a", maybeExt);
    llvm::BasicBlock *pathB =
        llvm::BasicBlock::Create(context, "path_b", maybeExt);
    llvm::BasicBlock *join =
        llvm::BasicBlock::Create(context, "join", maybeExt);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCondBr(builder.getInt1(false), pathA, pathB);
    builder.SetInsertPoint(pathA);
    builder.CreateCall(fwriteFn);
    builder.CreateBr(join);
    builder.SetInsertPoint(pathB);
    builder.CreateBr(join);
    builder.SetInsertPoint(join);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "partial_ext_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *pushBlock =
      llvm::BasicBlock::Create(context, "push_bb", caller);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit_bb", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(maybeExt);
  builder.CreateCondBr(builder.getInt1(false), pushBlock, exitBlock);
  builder.SetInsertPoint(pushBlock);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();
  builder.SetInsertPoint(exitBlock);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "partial-external internal callee is not a must-call summary");
  check(countLoadsOf(*caller, r10) == 1,
        "partial-ext pad register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "partial-ext module verifies after the pass");
}

// 正例 3：回收 pop 与补位 push 的互锁循环（共归纳），含叶函数与 unreachable 出口。
void testClobberedPadCoinductiveReclaimPopCycle() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-coinductive", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *leafMem = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0), "leaf_mem");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *mbszero = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "mbszero_leaf", module);
  {
    llvm::BasicBlock *leafEntry =
        llvm::BasicBlock::Create(context, "entry", mbszero);
    llvm::IRBuilder<> leafBuilder(leafEntry);
    leafBuilder.CreateStore(leafBuilder.getInt64(0), leafMem);
    leafBuilder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "coinductive_cycle", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *bb1 = llvm::BasicBlock::Create(context, "bb1", caller);
  llvm::BasicBlock *bb2 = llvm::BasicBlock::Create(context, "bb2", caller);
  llvm::BasicBlock *exitBranch =
      llvm::BasicBlock::Create(context, "exit_branch", caller);
  llvm::BasicBlock *leafExit =
      llvm::BasicBlock::Create(context, "leaf_exit", caller);
  llvm::BasicBlock *trapBlock =
      llvm::BasicBlock::Create(context, "trap_bb", caller);
  {
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(extSetup);
    builder.CreateBr(bb1);

    builder.SetInsertPoint(bb1);
    pushRegister(builder, rsp, r8);
    pushConstant(builder, rsp, 0);
    builder.CreateStore(builder.getInt64(7), r8);
    builder.CreateCall(snprintf);
    popRegister(builder, rsp, r9);
    popRegister(builder, rsp, r10);
    builder.CreateBr(bb2);

    builder.SetInsertPoint(bb2);
    pushRegister(builder, rsp, r9);
    pushConstant(builder, rsp, 0);
    builder.CreateStore(builder.getInt64(7), r9);
    builder.CreateCall(snprintf);
    popRegister(builder, rsp, rdi);
    builder.CreateStore(builder.getInt64(3), rdi);
    popRegister(builder, rsp, r8);
    builder.CreateCondBr(builder.getInt1(false), exitBranch, bb1);

    builder.SetInsertPoint(exitBranch);
    builder.CreateCondBr(builder.getInt1(false), leafExit, trapBlock);

    builder.SetInsertPoint(leafExit);
    builder.CreateCall(mbszero);
    builder.CreateRetVoid();

    builder.SetInsertPoint(trapBlock);
    builder.CreateUnreachable();
  }

  check(!llvm::verifyModule(module, &llvm::errs()),
        "coinductive module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "coinductive cycle pad pushes rewritten");
  check(countLoadsOf(*caller, r8) == 0,
        "coinductive cycle R8 pad read removed");
  check(countLoadsOf(*caller, r9) == 0,
        "coinductive cycle R9 pad read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "coinductive module verifies after the pass");
}

// 负例 3：pop %r8 后真实读 @R8（同寄存器保存恢复），必须保守保留。
void testCoinductiveReclaimPopSameRegSaveKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-coinductive-kept", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "same_reg_save", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, r9);
  popRegister(builder, rsp, r8);
  (void)builder.CreateLoad(builder.getInt64Ty(), r8);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "same-register save/restore pad push is kept");
  check(countLoadsOf(*caller, r8) >= 1,
        "same-register save/restore register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "same-reg-save module verifies after the pass");
}

// 负例 4：循环回边有真实（非 pop）写 @RCX 到达 push %rcx，保守拒绝。
void testClobberedPadLoopBackedgeRealWriteKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-loop-real-write", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "loop_real_write", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", caller);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  builder.CreateBr(loop);

  builder.SetInsertPoint(loop);
  pushRegister(builder, rsp, rcx);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateStore(builder.getInt64(42), rcx);
  builder.CreateCondBr(builder.getInt1(false), loop, exit);

  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "loop backedge real register write blocks pad rewrite");
  check(countLoadsOf(*caller, rcx) == 1,
        "loop backedge real-write register read is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "loop-real-write module verifies after the pass");
}

// 正例 4：无动态 alloca 的函数里，第二个调用点复用相同的 entry_sp 偏移，
// 先用 push 1 完整覆写 -8 槽再 pop %rdx 读回；该未验证读者读到的不是
// 第一个调用点 push %r10 写入的值，故第一个调用点的补位 push 仍可消除，
// 第二个调用点的 pop 序列与 @RDX 读保持完好。
void testClobberedPadReusedSlotOverwrittenAtOtherCallsite() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-reused-slot-overwritten", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "reused_slot_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(extSetup);
  // 调用点 1：push %r10（补位）+ push 0 + call + add 16, %rsp 回收。
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  // 调用点 2：复用相同的 entry_sp 偏移，push 1 先完整覆写 -8 槽，
  // pop %rdx 读回的是覆写值 1，不是调用点 1 的 push %r10。
  pushConstant(builder, rsp, 1);
  pushConstant(builder, rsp, 2);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, rcx);
  popRegister(builder, rsp, rdx);
  (void)builder.CreateLoad(builder.getInt64Ty(), rdx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "reused-slot module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "first callsite pad push rewritten despite reused-slot reader");
  check(countLoadsOf(*caller, r10) == 0,
        "reused-slot first callsite pad register read removed");
  check(countStoresTo(*caller, rdx) == 1,
        "second callsite pop %rdx kept");
  check(countLoadsOf(*caller, rdx) == 1,
        "second callsite load @RDX kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "second callsite @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "reused-slot module verifies after the pass");
}

// 正例 5：fp80 共享 load 另有真实 live 第三 user（写 @RAX）时，两条 push
// store 仍可消除，但该 load 不得登记为已擦除读，其前序 pop %r10 不被
// 误判为死回收。
void testFp80DoublePushSharedLoadWithLiveThirdUserKeptSafe() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fp80-live-third-user", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fp80_live_third_user",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::PointerType *pointerType = llvm::PointerType::get(context, 0);
  subtractDynamicStackPointer(builder, rsp, rax);
  builder.CreateCall(extSetup);
  pushConstant(builder, rsp, 1);
  pushConstant(builder, rsp, 2);
  builder.CreateCall(snprintf);
  popRegister(builder, rsp, rcx);
  popRegister(builder, rsp, r10);
  // %v = load @R10：同时喂给真实 live store 写 @RAX 与两条 fp80 push。
  llvm::Value *v = builder.CreateLoad(i64, r10);
  builder.CreateStore(v, rax);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(v, builder.CreateIntToPtr(sp1, pointerType));
  llvm::Value *sp1b = builder.CreateLoad(i64, rsp);
  llvm::Value *sp2 = builder.CreateAdd(sp1b, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(v, builder.CreateIntToPtr(sp2, pointerType));
  auto *i80 = llvm::IntegerType::get(context, 80);
  builder.CreateStore(llvm::ConstantInt::get(i80, 1),
                      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-live-third-user module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "fp80 double push rewritten despite live third user");
  check(countLoadsOf(*caller, r10) == 1,
        "shared fp80 load kept for live store to @RAX");
  check(countStoresTo(*caller, r10) == 1,
        "pop %r10 before shared fp80 load is kept");
  check(countStoresTo(*caller, rax) == 1,
        "live store through shared fp80 load is kept");
  check(countI80Stores(*caller) == 1, "fp80 i80 store kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-live-third-user module verifies after the pass");
}

// 正例：FUN_9380 形态的 wrapper 先调 @fwrite 再调 MayExternalClobber
// 内部函数后返回；caller 经条件分支在后继块 push %r10，无法靠 May
// 同块证据消除，必须 wrapper 拿到 MustExternalClobber（扫描穿过尾随
// May 调用、看到紧邻其前的 @fwrite）才可消除。对照的 push %rdx
// caller（同一 wrapper、同一后继块形态）必须保留：RDX 是 ABI 返回
// 寄存器，Must 扫描仍停步拒绝穿过 May 调用。
void testMustClobberWithTrailingMayClobberInternalCall() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-must-trailing-may", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  attachAbi(module);
  llvm::Function *fwriteFn = declareExternalVoid(module, "fwrite");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  llvm::Function *mayHelper =
      buildMayClobberHelper(module, "may_helper_trailing");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  // wrapper：call @fwrite -> call <May 内部函数> -> ret（唯一返回路径）。
  llvm::Function *wrapper = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "trailing_may_wrapper",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapper));
    builder.CreateCall(fwriteFn);
    builder.CreateCall(mayHelper);
    builder.CreateRetVoid();
  }
  // caller：调 wrapper 后经条件分支到后继块才 push reg + call，
  // May 同块规则不适用，只能靠 wrapper 的 MustExternalClobber。
  auto buildCaller = [&](llvm::GlobalVariable *reg,
                         llvm::StringRef name) -> llvm::Function * {
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::BasicBlock *pushBlock =
        llvm::BasicBlock::Create(context, "push_bb", caller);
    llvm::BasicBlock *exitBlock =
        llvm::BasicBlock::Create(context, "exit_bb", caller);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(wrapper);
    builder.CreateCondBr(builder.getInt1(false), pushBlock, exitBlock);
    builder.SetInsertPoint(pushBlock);
    pushRegister(builder, rsp, reg);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(snprintf);
    addStackPointer(builder, rsp, 16);
    builder.CreateRetVoid();
    builder.SetInsertPoint(exitBlock);
    builder.CreateRetVoid();
    return caller;
  };
  llvm::Function *callerR10 = buildCaller(r10, "trailing_may_r10_caller");
  llvm::Function *callerRdx = buildCaller(rdx, "trailing_may_rdx_caller");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "trailing-May module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "preceding fwrite gives wrapper Must clobber past trailing May call");
  check(countLoadsOf(*callerR10, r10) == 0,
        "R10 pad push after trailing-May wrapper removed");
  check(countLoadsOf(*callerRdx, rdx) == 1,
        "RDX pad push kept: Must scan does not penetrate the May call");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "trailing-May module verifies after the pass");
}

// 负例：wrapper 先调 @fwrite 再调只局部写 @R10、不调任何外部函数的
// 内部叶函数（MayExternalClobber == 0 且非 Preserves）。Must 扫描不
// 穿过该调用，后继块的 push %r10 保守保留。
void testMustClobberTrailingPureWriteLeafKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-must-trailing-pure-write", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  attachAbi(module);
  llvm::Function *fwriteFn = declareExternalVoid(module, "fwrite");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  // 纯写叶：只 store 到 @R10 后返回，不调任何函数。
  llvm::Function *leaf = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "pure_write_leaf", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", leaf));
    builder.CreateStore(builder.getInt64(0), r10);
    builder.CreateRetVoid();
  }
  // wrapper：call @fwrite -> call <纯写叶> -> ret。
  llvm::Function *wrapper = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "trailing_pure_wrapper",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapper));
    builder.CreateCall(fwriteFn);
    builder.CreateCall(leaf);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "trailing_pure_caller",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::BasicBlock *pushBlock =
        llvm::BasicBlock::Create(context, "push_bb", caller);
    llvm::BasicBlock *exitBlock =
        llvm::BasicBlock::Create(context, "exit_bb", caller);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(wrapper);
    builder.CreateCondBr(builder.getInt1(false), pushBlock, exitBlock);
    builder.SetInsertPoint(pushBlock);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(snprintf);
    addStackPointer(builder, rsp, 16);
    builder.CreateRetVoid();
    builder.SetInsertPoint(exitBlock);
    builder.CreateRetVoid();
  }

  check(!llvm::verifyModule(module, &llvm::errs()),
        "trailing-pure-write module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "pure-write leaf (May==0) blocks Must scan from reaching fwrite");
  check(countLoadsOf(*caller, r10) == 1,
        "R10 pad push after pure-write-leaf wrapper is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "trailing-pure-write module verifies after the pass");
}

// 正例：序言补位 push %rcx 后连续两次顺序调用，尾声 pop %rdx。
// 到达定义反向搜索被第一次调用截断（Blocked、defs 为空），放宽路径靠
// 入口块位置 + 已知定义全为补位本身 + 补位槽未被触碰/未逃逸放行，
// push/pop 成对消除。
void testProloguePadEpilogueReclaimAcrossMultipleCalls() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-multi-call", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  {
    llvm::IRBuilder<> calleeBuilder(
        llvm::BasicBlock::Create(context, "entry", callee));
    calleeBuilder.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_multi_call",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rcx);
  builder.CreateCall(callee);
  builder.CreateCall(callee);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-multi-call module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1, "multi-call prologue pad found");
  check(summary.ProloguePadsRewritten == 1,
        "multi-call prologue pad rewritten across sequential calls");
  check(summary.ReclaimLoadsRewritten == 1,
        "multi-call epilogue pop rewritten across sequential calls");
  check(countLoadsOf(*function, rcx) == 0, "multi-call pad register read removed");
  check(countStoresTo(*function, rdx) == 0, "multi-call pop register write removed");
  check(countLoadsOf(*function, rbx) == 1, "callee-saved save kept");
  check(countStoresTo(*function, rbx) == 1, "callee-saved restore kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-multi-call module verifies after the pass");
}

// 负例：同上形态，但两次调用之间显式覆写补位栈槽。尾声 pop 读到的是
// 覆写值而不是补位 push，放宽路径必须拒绝成对回收，pop 保留。
void testProloguePadEpilogueReclaimRejectedWhenSlotOverwritten() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-multi-overwritten", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee0", module);
  {
    llvm::IRBuilder<> calleeBuilder(
        llvm::BasicBlock::Create(context, "entry", callee));
    calleeBuilder.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_multi_overwritten",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rcx);
  builder.CreateCall(callee);
  // 两次调用之间显式覆写补位槽（当前 SP 正指向补位槽）。
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  builder.CreateStore(builder.getInt64(42),
                      builder.CreateIntToPtr(sp, pointerType));
  builder.CreateCall(callee);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-multi-overwritten module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "overwritten-slot prologue pad still found");
  check(summary.ReclaimLoadsRewritten == 0,
        "epilogue reclaim rejected when pad slot overwritten between calls");
  check(countStoresTo(*function, rdx) == 1,
        "pop reading overwritten slot is kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "overwritten-slot @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-multi-overwritten module verifies after the pass");
}

// fp80 双 push -> fstpt 形态的 caller（error 用例共用）：push %rdi 两次后
// 在当前 SP 写 80 位长 double，再把 status 写 @RDI 并调用 @error。
llvm::Function *buildFp80DoublePushBeforeError(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rdi, uint64_t status) {
  llvm::LLVMContext &context = module.getContext();
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fp80_error_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushRegister(builder, rsp, rdi);
  pushRegister(builder, rsp, rdi);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  auto *i80 = llvm::IntegerType::get(context, 80);
  builder.CreateStore(llvm::ConstantInt::get(i80, 1),
                      builder.CreateIntToPtr(sp, pointerType));
  builder.CreateStore(builder.getInt64(status), rdi);
  builder.CreateCall(module.getFunction("error"));
  builder.CreateRetVoid();
  return caller;
}

// 正例：status 为非零常量时 @error 是 noreturn，长 double 双 push 的
// 前向布局在该调用处终止，两条 push 可消除。
void testFp80DoublePushEliminatedBeforeNonZeroError() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fp80-error-nonzero", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  (void)declareExternalVoid(module, "error");
  llvm::Function *caller =
      buildFp80DoublePushBeforeError(module, rsp, rdi, 1);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-error-nonzero module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 2,
        "fp80 double push before non-zero error rewritten");
  check(countLoadsOf(*caller, rdi) == 0,
        "fp80 double push register reads removed before error");
  check(countI80Stores(*caller) == 1, "fp80 i80 store kept before error");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "fp80-error @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-error-nonzero module verifies after the pass");
}

// 负例：status 为零常量时 @error 会正常返回，不是 noreturn，双 push
// 前向布局无法在调用后回收，必须保守保留。
void testFp80DoublePushPreservedBeforeZeroError() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fp80-error-zero", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  (void)declareExternalVoid(module, "error");
  llvm::Function *caller =
      buildFp80DoublePushBeforeError(module, rsp, rdi, 0);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-error-zero module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "fp80 double push before zero error is kept");
  check(countLoadsOf(*caller, rdi) == 2,
        "fp80 double push register reads kept before zero error");
  check(countI80Stores(*caller) == 1, "fp80 i80 store kept before zero error");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-error-zero module verifies after the pass");
}

// 正例：call @strtof 后 push %rdx + push %r13 再调用。strtof 已知原型
// MaxReturnRegisters == 1，RDX 是纯外部 clobber，push %rdx 可消除；
// push %r13 是 callee-saved 真实槽，保持。
void testClobberPadPushEliminatedAfterStrtofRdx() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-clobber-after-strtof", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  attachAbi(module);
  llvm::Function *strtofFn = declareExternalVoid(module, "strtof");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "strtof_rdx_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(strtofFn);
  pushRegister(builder, rsp, rdx);
  pushRegister(builder, rsp, r13);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "strtof-rdx module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "push %rdx after strtof rewritten as clobbered pad");
  check(countLoadsOf(*caller, rdx) == 0,
        "strtof-clobbered RDX register read removed");
  check(countLoadsOf(*caller, r13) == 1,
        "callee-saved push %r13 kept after strtof");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "strtof-rdx @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "strtof-rdx module verifies after the pass");
}

// 正例：分支 1 的调用点补位 push %r10 与分支 2 的延后 pop %rdx 同槽
// (off = -24)，但后者跨 ext1/ext2 被截断为 Blocked 且不在 ext2 的
// outgoing 区内而被保留；该保留 pop 不应误取消分支 1 的调用点补位。
void testCallsitePadNotUnmarkedByOtherBlockedPop() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callsite-other-blocked-pop", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *knownD8 =
      buildCalleeWithStackBytes(module, rsp, "known_d8", 8);
  llvm::Function *ext1 = declareExternalVoid(module, "ext1");
  llvm::Function *ext2 = declareExternalVoid(module, "ext2");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callsite_other_blocked_pop",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *branch1 =
      llvm::BasicBlock::Create(context, "branch1", function);
  llvm::BasicBlock *branch2 =
      llvm::BasicBlock::Create(context, "branch2", function);
  llvm::IRBuilder<> builder(entry);
  // 两条分支前已有两级 callee-saved 保存，分支内首个 push 落在 off = -24。
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, r12);
  builder.CreateCondBr(builder.getInt1(true), branch1, branch2);

  builder.SetInsertPoint(branch1);
  // 调用点补位 push %r10 (off = -24) + 栈参数 push %r14 + call @known_d8。
  pushRegister(builder, rsp, r10);
  pushRegister(builder, rsp, r14);
  builder.CreateCall(knownD8);
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  builder.SetInsertPoint(branch2);
  pushRegister(builder, rsp, r15);
  pushRegister(builder, rsp, r14);
  builder.CreateCall(ext1);
  builder.CreateCall(ext2);
  popRegister(builder, rsp, rax);
  // pop %rdx 落在 off = -24，跨 ext1/ext2 被截断为 Blocked 且被保留。
  popRegister(builder, rsp, rdx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "callsite-other-blocked-pop module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten >= 1,
        "branch1 callsite pad push rewritten despite other branch blocked pop");
  check(summary.PairUnmarkedPushes == 0,
        "other branch blocked pop does not unmark callsite pad push");
  check(countLoadsOf(*function, r10) == 0,
        "branch1 pad push @R10 register read removed");
  check(countStoresTo(*function, r10) == 0,
        "branch1 no store writing @R10 remains");
  check(countStoresTo(*function, rdx) == 1,
        "branch2 blocked pop %rdx register write kept");
  check(countLoadsOf(*function, r14) == 2, "stack argument pushes kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "callsite-other-blocked-pop @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "callsite-other-blocked-pop module verifies after the pass");
}

// 负例：序言补位 push %rcx (off = -24) 经两次外部调用后分两条出口。
// 出口 1 的 pop %rdx 满足序言多调用放宽回收；出口 2 的 pop %rax 在
// ret 前仍被读取而被保留且 Blocked，同槽保留 pop 仍可能读到序言补位，
// 因此入口 push %rcx 必须被连带 unmark。
void testProloguePadUnmarkedByKeptBlockedPop() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-kept-blocked-pop", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *ext1 = declareExternalVoid(module, "ext1");
  llvm::Function *ext2 = declareExternalVoid(module, "ext2");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_kept_blocked_pop",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *exit1 =
      llvm::BasicBlock::Create(context, "exit1", function);
  llvm::BasicBlock *exit2 =
      llvm::BasicBlock::Create(context, "exit2", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  pushRegister(builder, rsp, rbp);
  pushRegister(builder, rsp, rbx);
  // 序言补位 push %rcx 落在 off = -24。
  pushRegister(builder, rsp, rcx);
  builder.CreateCall(ext1);
  builder.CreateCall(ext2);
  builder.CreateCondBr(builder.getInt1(true), exit1, exit2);

  builder.SetInsertPoint(exit1);
  popRegister(builder, rsp, rdx);
  popRegister(builder, rsp, rbx);
  popRegister(builder, rsp, rbp);
  builder.CreateRetVoid();

  builder.SetInsertPoint(exit2);
  popRegister(builder, rsp, rax);
  // pop 出来的 @RAX 在 ret 前还要用：该 pop 不能被重写，须保留。
  builder.CreateStore(builder.CreateLoad(i64, rax), rdi);
  popRegister(builder, rsp, rbx);
  popRegister(builder, rsp, rbp);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-kept-blocked-pop module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1, "prologue pad still found");
  check(summary.PairUnmarkedPushes >= 1,
        "kept blocked pop unmarks the prologue pad push");
  check(countLoadsOf(*function, rcx) == 1,
        "prologue pad push %rcx store kept in IR");
  check(countStoresTo(*function, rax) == 1,
        "kept blocked pop %rax register write stays");
  check(countStoresTo(*function, rdx) == 0,
        "relaxed exit1 pop %rdx register write removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-kept-blocked-pop module verifies after the pass");
}

// 负例：无前置常量 push 的独立 `sub $8, %rsp` 帧分配紧跟 callee-saved
// 保存，之后才是 `push %r8; call internal_callee(读 [RSP+8])`。pairedPush
// 前瞻必须因缺少同槽配对 push 而截断序言区，不能把 push %r8 当序言补位。
void testProloguePadRejectsStandaloneSubRspFrame() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-standalone-sub-rsp", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  llvm::Function *callee =
      buildCalleeWithStackBytes(module, rsp, "internal_callee", 8);
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_standalone_sub_rsp",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  pushRegister(builder, rsp, rbx);
  // 独立 sub $8, %rsp：没有配对的栈槽 push store。
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(-8));
  builder.CreateStore(next, rsp);
  pushRegister(builder, rsp, r8);
  builder.CreateCall(callee);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "standalone-sub-rsp module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 0,
        "standalone sub-rsp ends the prologue push sequence");
  check(summary.ProloguePadsRewritten == 0,
        "standalone sub-rsp does not rewrite a prologue pad");
  check(countLoadsOf(*function, r8) == 1,
        "push %r8 after standalone sub-rsp register read kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "standalone sub-rsp @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "standalone-sub-rsp module verifies after the pass");
}

// 负例：`push %rbx; push %rax; call internal_callee(读 [RSP+8])`。
// 序言 push %rax 落在 callee 读取的栈实参槽上，必须由
// unmarkUnsafeProloguePadPush() 直接撤销；后续异寄存器 pop %rdx 也不能被删。
void testProloguePadUnsafeInternalCalleeUnmarked() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-unsafe-internal", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  llvm::Function *callee =
      buildCalleeWithStackBytes(module, rsp, "internal_callee", 8);
  llvm::Function *callee0 = createEmptyVoidCallee(module, "callee0");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_unsafe_internal",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rax);
  builder.CreateCall(callee);
  // 再经过一次 D=0 调用，使 pop 不在 internal_callee 的 outgoing 区里。
  builder.CreateCall(callee0);
  popRegister(builder, rsp, rdx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "unsafe-internal-prologue module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "unsafe-internal prologue pad still found");
  check(summary.PairUnmarkedPushes >= 1,
        "internal callee reading stack args unmarks the prologue pad push");
  check(summary.ProloguePadsRewritten == 0,
        "unsafe prologue pad is not rewritten");
  check(countLoadsOf(*function, rax) == 1,
        "unsafe prologue pad %rax register read kept");
  check(countStoresTo(*function, rdx) == 1,
        "different-register pop %rdx is not wrongly removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "unsafe-internal-prologue module verifies after the pass");
}

// 负例：内部 callee 因间接尾调用被标 Incomplete 而 !ExactUpperBound，
// 但 Known 且 Bytes >= 8；unmarkUnsafeProloguePadPush() 不得要求
// ExactUpperBound，只要补位槽落在 Bytes 下界内就必须撤销。
void testProloguePadUnsafeNonExactKnownInternalCalleeUnmarked() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-nonexact-known", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *internalCallee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "nonexact_internal_callee",
      module);
  {
    llvm::BasicBlock *calleeEntry =
        llvm::BasicBlock::Create(context, "entry", internalCallee);
    llvm::IRBuilder<> calleeBuilder(calleeEntry);
    llvm::Type *i64 = calleeBuilder.getInt64Ty();
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Value *sp = calleeBuilder.CreateLoad(i64, rsp);
    // 读 entry_sp+8（D 下界 8）。
    (void)calleeBuilder.CreateLoad(
        i64, calleeBuilder.CreateIntToPtr(
                calleeBuilder.CreateAdd(sp, calleeBuilder.getInt64(8)),
                pointerType));
    // 间接尾调用标 Incomplete -> !ExactUpperBound（Known 仍为 true）。
    auto *tailFp = new llvm::GlobalVariable(
        module, pointerType, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantPointerNull::get(pointerType), "tail_fp");
    llvm::Value *fp = calleeBuilder.CreateLoad(pointerType, tailFp);
    llvm::CallInst *tailCall = calleeBuilder.CreateCall(
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false), fp);
    tailCall->setTailCall(true);
    calleeBuilder.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_nonexact_known",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rax);
  builder.CreateCall(internalCallee);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "nonexact-known-prologue module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "non-exact known callee prologue pad still found");
  check(summary.PairUnmarkedPushes >= 1,
        "Known non-ExactUpperBound callee Bytes lower bound unmarks the pad");
  check(summary.ProloguePadsRewritten == 0,
        "non-exact known callee prologue pad is not rewritten");
  check(countLoadsOf(*function, rax) == 1,
        "non-exact known callee prologue pad %rax register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "nonexact-known-prologue module verifies after the pass");
}

// 多路径到达变参调用点补位 push 的场景：一条路径在到达 push %rcx 前
// 本地写入 @RCX，另一条路径经过外部调用 clobber。join 块里依次是
// `push %rcx`（对齐补位候选）+ 3 个栈实参（24B）+ `call @__snprintf_chk`
// + `add $32, %rsp`。无调用点提示时无法 sound 断定 D，须保守保留；
// 提示钉死 stack_arg_bytes=24（或 vararg_int_args 推导 D=24）后应消除。
void checkHintedVarargPadCase(
    const std::optional<notdec::bin2llvm::NativeCallsiteHint> &hint,
    bool expectElided, const std::string &label,
    bool secondSameCalleeCall = false) {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-hinted-vararg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "hinted_vararg_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *localWrite =
      llvm::BasicBlock::Create(context, "local_write", caller);
  llvm::BasicBlock *extClobber =
      llvm::BasicBlock::Create(context, "ext_clobber", caller);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", caller);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(true), localWrite, extClobber);
  builder.SetInsertPoint(localWrite);
  builder.CreateStore(builder.getInt64(42), rcx);
  builder.CreateBr(join);
  builder.SetInsertPoint(extClobber);
  builder.CreateCall(extSetup);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  pushRegister(builder, rsp, rcx);
  pushConstant(builder, rsp, 0);
  pushConstant(builder, rsp, 1);
  pushConstant(builder, rsp, 2);
  builder.CreateCall(snprintf);
  addStackPointer(builder, rsp, 32);
  if (secondSameCalleeCall) {
    builder.CreateCall(snprintf);
  }
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  if (hint) {
    options.CallsiteHints = {*hint};
  }
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  if (getenv("PAD_TEST_DEBUG") != nullptr) {
    notdec::bin2llvm::printNativeStackPadSlotSummary(summary, llvm::errs());
  }

  check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
        label + ": clobbered pad push rewrite count");
  check(countLoadsOf(*caller, rcx) == (expectElided ? 0 : 1),
        label + ": pad push %rcx register read " +
            (expectElided ? "removed" : "kept"));
  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies after the pass");
}

notdec::bin2llvm::NativeCallsiteHint hintedVarargHint() {
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "hinted_vararg_caller";
  hint.Callee = "__snprintf_chk";
  hint.Block = "join";
  hint.Occurrence = 0;
  return hint;
}

// 正例 1：无 hint 时多路径 push %rcx 保守保留，钉死 stack_arg_bytes=24 后消除。
void testHintedVarArgStackBytesElidesPad() {
  checkHintedVarargPadCase(std::nullopt, false,
                           "hinted vararg without hint");
  auto hint = hintedVarargHint();
  hint.StackArgBytes = 24;
  checkHintedVarargPadCase(hint, true, "hinted vararg stack_arg_bytes=24");
}

// 正例 2：__snprintf_chk 固定 5 个 GP 实参 + vararg_int_args=4，
// 按 SysV 推导 stack_args = 5+4-6 = 3，D=24，同样消除。
void testHintedVarArgIntArgsElidesPad() {
  auto hint = hintedVarargHint();
  hint.VarArgIntArgs = 4;
  checkHintedVarargPadCase(hint, true, "hinted vararg vararg_int_args=4");
}

// 负例：stack_arg_bytes=32 声称 32B 全是真实栈实参，与真实布局
// （补位 8B + 实参 24B）不满足精确相等，必须保守保留 push %rcx。
void testHintedVarArgWrongStackBytesKept() {
  auto hint = hintedVarargHint();
  hint.StackArgBytes = 32;
  checkHintedVarargPadCase(hint, false, "hinted vararg stack_arg_bytes=32");
}

// 正例（stage 稳定回退）：hint.Block 在当前 IR 中不存在，但 caller 内
// 同 callee (__snprintf_chk) 调用点唯一且 occurrence==0，回退应生效并
// 消除补位 push。
void testHintedVarArgMissingBlockFallbackElidesPad() {
  auto hint = hintedVarargHint();
  hint.Block = "missing_block";
  hint.StackArgBytes = 24;
  checkHintedVarargPadCase(hint, true,
                           "hinted vararg missing block unique fallback");
}

// 负例（stage 稳定保守）：caller 内有 2 个同 callee 调用点且
// hint.Block 不存在时绝不回退猜测，补位 push 必须保留。
void testHintedVarArgMissingBlockAmbiguousKept() {
  auto hint = hintedVarargHint();
  hint.Block = "missing_block";
  hint.StackArgBytes = 24;
  checkHintedVarargPadCase(hint, false,
                           "hinted vararg missing block ambiguous kept",
                           /*secondSameCalleeCall=*/true);
}

std::string capturePadStderr(const std::function<void()> &fn) {
  llvm::errs().flush();
  std::fflush(stderr);
  int saved = dup(STDERR_FILENO);
  char path[] = "/tmp/notdec-stack-pad-stderr-XXXXXX";
  int fd = mkstemp(path);
  if (saved < 0 || fd < 0) {
    if (saved >= 0) {
      close(saved);
    }
    if (fd >= 0) {
      close(fd);
    }
    fn();
    return std::string();
  }
  dup2(fd, STDERR_FILENO);
  fn();
  llvm::errs().flush();
  std::fflush(stderr);
  dup2(saved, STDERR_FILENO);
  close(saved);
  close(fd);
  std::ifstream input(path);
  std::string text((std::istreambuf_iterator<char>(input)),
                   std::istreambuf_iterator<char>());
  input.close();
  unlink(path);
  return text;
}

// 同一 caller 内两个同 callee 调用点，hint 的旧 block 名已漂移：
// 正例仅靠 func_occurrence=1 精确命中第 2 个调用点而不误伤第 1 个；
// 负例 func_occurrence 越界不匹配并触发带 func_occurrence 的 unmatched 告警。
void checkHintedVarArgFuncOccurrenceCase(
    const notdec::bin2llvm::NativeCallsiteHint &hint, bool expectSecondMatched,
    bool expectUnmatchedWarning, const std::string &label) {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-hinted-func-occurrence", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "hinted_vararg_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *localWrite1 =
      llvm::BasicBlock::Create(context, "local_write_1", caller);
  llvm::BasicBlock *extClobber1 =
      llvm::BasicBlock::Create(context, "ext_clobber_1", caller);
  llvm::BasicBlock *join1 =
      llvm::BasicBlock::Create(context, "join_1", caller);
  llvm::BasicBlock *localWrite2 =
      llvm::BasicBlock::Create(context, "local_write_2", caller);
  llvm::BasicBlock *extClobber2 =
      llvm::BasicBlock::Create(context, "ext_clobber_2", caller);
  llvm::BasicBlock *join2 =
      llvm::BasicBlock::Create(context, "join_2", caller);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(true), localWrite1, extClobber1);
  builder.SetInsertPoint(localWrite1);
  builder.CreateStore(builder.getInt64(42), rcx);
  builder.CreateBr(join1);
  builder.SetInsertPoint(extClobber1);
  builder.CreateCall(extSetup);
  builder.CreateBr(join1);
  builder.SetInsertPoint(join1);
  auto emitCall = [&]() {
    pushRegister(builder, rsp, rcx);
    pushConstant(builder, rsp, 0);
    pushConstant(builder, rsp, 1);
    pushConstant(builder, rsp, 2);
    llvm::CallInst *call = builder.CreateCall(snprintf);
    addStackPointer(builder, rsp, 32);
    return call;
  };
  llvm::CallInst *firstCall = emitCall();
  builder.CreateCondBr(builder.getInt1(true), localWrite2, extClobber2);
  builder.SetInsertPoint(localWrite2);
  builder.CreateStore(builder.getInt64(42), rcx);
  builder.CreateBr(join2);
  builder.SetInsertPoint(extClobber2);
  builder.CreateCall(extSetup);
  builder.CreateBr(join2);
  builder.SetInsertPoint(join2);
  (void)emitCall();
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  options.CallsiteHints = {hint};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  notdec::bin2llvm::NativeStackPadSlotSummary summary;
  std::string warnings = capturePadStderr([&] {
    summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  });

  size_t loadsBeforeFirst = 0;
  size_t loadsAfterFirst = 0;
  bool seenFirstCall = false;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    if (&inst == firstCall) {
      seenFirstCall = true;
      continue;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr ||
        load->getPointerOperand()->stripPointerCasts() != rcx) {
      continue;
    }
    if (seenFirstCall) {
      ++loadsAfterFirst;
    } else {
      ++loadsBeforeFirst;
    }
  }
  check(summary.ClobberedPadPushesRewritten == (expectSecondMatched ? 1 : 0),
        label + ": only func_occurrence matched callsite pad is rewritten");
  check(loadsBeforeFirst == 1 && loadsAfterFirst == (expectSecondMatched ? 0 : 1),
        label + ": first callsite pad is preserved and second matched only");
  const std::string warningNeedle =
      "warning: unmatched callsite semantic hint: caller=hinted_vararg_caller "
      "callee=__snprintf_chk block=renamed_block occurrence=0 "
      "func_occurrence=99";
  if (expectUnmatchedWarning) {
    check(warnings.find(warningNeedle) != std::string::npos,
          label + ": unmatched warning includes func_occurrence (got: " +
              warnings + ")");
  } else {
    check(warnings.find("warning: unmatched callsite semantic hint") ==
              std::string::npos,
          label + ": matched func_occurrence emits no unmatched warning");
  }
  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies after the pass");
}

void testHintedVarArgFuncOccurrenceDriftMatchesSecond() {
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "hinted_vararg_caller";
  hint.Callee = "__snprintf_chk";
  hint.Block = "renamed_block";
  hint.Occurrence = 0;
  hint.FuncOccurrence = 1;
  hint.StackArgBytes = 24;
  checkHintedVarArgFuncOccurrenceCase(
      hint, /*expectSecondMatched=*/true, /*expectUnmatchedWarning=*/false,
      "hinted vararg func_occurrence=1 drift matches second");
}

void testHintedVarArgFuncOccurrenceOutOfRangeWarns() {
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "hinted_vararg_caller";
  hint.Callee = "__snprintf_chk";
  hint.Block = "renamed_block";
  hint.Occurrence = 0;
  hint.FuncOccurrence = 99;
  hint.StackArgBytes = 24;
  checkHintedVarArgFuncOccurrenceCase(
      hint, /*expectSecondMatched=*/false, /*expectUnmatchedWarning=*/true,
      "hinted vararg func_occurrence=99 out of range warns");
}

// block 仍精确命中第 1 个调用点但 func_occurrence 指向第 2 个调用点：
// 两者冲突时以稳定的 func_occurrence 为准，避免同名块复用误伤第 1 个点。
void testHintedVarArgBlockConflictFuncOccurrenceWins() {
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "hinted_vararg_caller";
  hint.Callee = "__snprintf_chk";
  hint.Block = "join_1";
  hint.Occurrence = 0;
  hint.FuncOccurrence = 1;
  hint.StackArgBytes = 24;
  checkHintedVarArgFuncOccurrenceCase(
      hint, /*expectSecondMatched=*/true, /*expectUnmatchedWarning=*/false,
      "hinted vararg block/function occurrence conflict func_occurrence wins");
}

// ---------------------------------------------------------------------------
// fp80 双 push 回收 pop 之后的死活判定（isRegisterDeadAfter 穿透）：
// 形态为 2×push(共享 load @R8) + store i80 + call ext_setup + pop %TEST
// + add $8,%rsp，随后才是被测调用。pop 的死活必须穿透被测调用证明：
// 大纯叶（>64 条指令、无非 helper 调用、不读被测寄存器）后接 strlen
// 外部 clobber，或变参 __sprintf_chk 经调用点提示证明不读被测寄存器。
// ---------------------------------------------------------------------------
void checkFp80DeadAfterCallCase(llvm::StringRef label,
                                llvm::StringRef popRegisterName,
                                bool useLargeLeaf, unsigned varArgIntArgs,
                                bool expectElided) {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fp80-dead-after", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *popReg =
      popRegisterName == "R8" ? r8 : createRegisterGlobal(module, "RAX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *sprintfChk = declareExternalVoid(module, "__sprintf_chk");
  llvm::Function *strlenFn = declareExternalVoid(module, "strlen");

  llvm::Function *largeLeaf = nullptr;
  if (useLargeLeaf) {
    auto *leafType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    largeLeaf = llvm::Function::Create(leafType,
                                       llvm::GlobalValue::InternalLinkage,
                                       "large_pure_leaf", module);
    llvm::BasicBlock *leafEntry =
        llvm::BasicBlock::Create(context, "entry", largeLeaf);
    llvm::IRBuilder<> leafBuilder(leafEntry);
    llvm::Value *value =
        leafBuilder.CreateLoad(leafBuilder.getInt64Ty(), rsp);
    for (unsigned i = 0; i < 100; ++i) {
      value = leafBuilder.CreateAdd(value, leafBuilder.getInt64(1));
    }
    leafBuilder.CreateRetVoid();
    size_t leafInstCount = 0;
    for (const llvm::Instruction &inst : llvm::instructions(*largeLeaf)) {
      (void)inst;
      ++leafInstCount;
    }
    check(leafInstCount > 64 && leafInstCount <= 1024,
          label.str() + ": large leaf instruction count in (64, 1024]");
  }

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fp80_dead_after_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *shared = builder.CreateLoad(i64, r8);
  llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
  llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
  builder.CreateStore(sp1, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
  llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
  builder.CreateStore(sp2, rsp);
  builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateStore(
      llvm::ConstantInt::get(context, llvm::APInt(80, 0x1234)),
      builder.CreateIntToPtr(sp2, pointerType));
  builder.CreateCall(extSetup);
  popRegister(builder, rsp, popReg);
  addStackPointer(builder, rsp, 8);
  if (useLargeLeaf) {
    builder.CreateCall(largeLeaf);
    builder.CreateCall(strlenFn);
  } else {
    builder.CreateCall(sprintfChk);
  }
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        label.str() + ": module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  if (!useLargeLeaf) {
    notdec::bin2llvm::NativeCallsiteHint hint;
    hint.Caller = "fp80_dead_after_caller";
    hint.Callee = "__sprintf_chk";
    hint.Block = "entry";
    hint.Occurrence = 0;
    hint.VarArgIntArgs = varArgIntArgs;
    options.CallsiteHints = {hint};
  }
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  if (getenv("PAD_TEST_DEBUG") != nullptr) {
    notdec::bin2llvm::printNativeStackPadSlotSummary(summary, llvm::errs());
  }

  check(summary.ClobberedPadPushesRewritten == (expectElided ? 2 : 0),
        label.str() + ": fp80 double push rewrite count");
  check(countLoadsOf(*caller, r8) == (expectElided ? 0 : 1),
        label.str() + ": shared fp80 push register read " +
            (expectElided ? "removed" : "kept"));
  check(countLongDoubleStores(*caller) == 1,
        label.str() + ": i80 store to the long double slot is kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        label.str() + ": module verifies after the pass");
}

// 正例 1：>64 条指令（100 条 add + load/ret）的纯叶内部函数位于
// pop %r8 之后、strlen 外部 clobber 之前，不读 @R8，死活判定应穿透它。
void testFp80DeadAfterLargeLeafElided() {
  checkFp80DeadAfterCallCase("fp80 dead-after large leaf", "R8",
                             /*useLargeLeaf=*/true, /*varArgIntArgs=*/0,
                             /*expectElided=*/true);
}

// 正例 2：变参 __sprintf_chk（固定 4 GP）位于 pop %r8 之后，提示
// vararg_int_args=0 时 4+0 <= argIndex(R8)=4，判定为不读而 clobber。
void testFp80DeadAfterVarargHintZeroElided() {
  checkFp80DeadAfterCallCase("fp80 dead-after vararg hint 0", "R8",
                             /*useLargeLeaf=*/false, /*varArgIntArgs=*/0,
                             /*expectElided=*/true);
}

// 负例 1：同正例 2，但 vararg_int_args=1 时 4+1 > argIndex(R8)=4，
// R8 可能被读，必须保守保留 fp80 双 push。
void testFp80DeadAfterVarargHintOneKept() {
  checkFp80DeadAfterCallCase("fp80 dead-after vararg hint 1", "R8",
                             /*useLargeLeaf=*/false, /*varArgIntArgs=*/1,
                             /*expectElided=*/false);
}

// 负例 2：同正例 2，但回收目标是 pop %rax；即使 vararg_int_args=0，
// SysV 变参调用仍读 AL，必须保守保留 fp80 双 push。
void testFp80DeadAfterVarargHintZeroRaxKept() {
  checkFp80DeadAfterCallCase("fp80 dead-after vararg hint 0 rax", "RAX",
                             /*useLargeLeaf=*/false, /*varArgIntArgs=*/0,
                             /*expectElided=*/false);
}

// 跨块 fp80 构造：块 A 双 push %rdi 后菱形分支，分支块汇合到
// 块 C 做 store i80 + call + 双 pop（pop 结果随后全宽覆写）。
// badBranch 时分支块在汇合前读取 [rsp] 栈槽，必须保守拒绝。
llvm::Function *buildFp80CrossBlockCaller(llvm::Module &module,
                                          llvm::GlobalVariable *rsp,
                                          llvm::GlobalVariable *rdi,
                                          llvm::GlobalVariable *rdx,
                                          llvm::GlobalVariable *r8,
                                          llvm::GlobalVariable *r9,
                                          bool badBranch) {
  llvm::LLVMContext &context = module.getContext();
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::Type::getInt1Ty(context)}, false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fp80_cross_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *branch =
      llvm::BasicBlock::Create(context, "branch", caller);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", caller);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *pointerType = llvm::PointerType::get(context, 0);

  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rdi);
  pushRegister(builder, rsp, rdi);
  builder.CreateCondBr(caller->getArg(0), branch, merge);

  builder.SetInsertPoint(branch);
  if (badBranch) {
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *slot =
        builder.CreateLoad(i64, builder.CreateIntToPtr(sp, pointerType));
    builder.CreateStore(slot, rdx);
  } else {
    builder.CreateStore(builder.getInt64(42), rdx);
  }
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  auto *i80 = llvm::IntegerType::get(context, 80);
  builder.CreateStore(llvm::ConstantInt::get(i80, 1),
                      builder.CreateIntToPtr(sp, pointerType));
  builder.CreateCall(module.getFunction("__snprintf_chk"));
  popRegister(builder, rsp, r8);
  popRegister(builder, rsp, r9);
  partialWriteLow32(builder, r8, 0);
  partialWrite32At(builder, r8, 0, 32);
  builder.CreateStore(builder.getInt64(1), r9);
  builder.CreateRetVoid();
  return caller;
}

void checkFp80CrossBlockCase(bool badBranch, bool expectElided,
                             const char *label) {
  llvm::LLVMContext context;
  llvm::Module module(badBranch ? "stack-pad-slot-fp80-cross-bad"
                              : "stack-pad-slot-fp80-cross",
                      context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  attachAbi(module);
  (void)declareExternalVoid(module, "__snprintf_chk");
  llvm::Function *caller = buildFp80CrossBlockCaller(
      module, rsp, rdi, rdx, r8, r9, badBranch);

  check(!llvm::verifyModule(module, &llvm::errs()),
        std::string(label) + ": module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  if (getenv("PAD_TEST_DEBUG") != nullptr) {
    notdec::bin2llvm::printNativeStackPadSlotSummary(summary, llvm::errs());
  }

  check(summary.ClobberedPadPushesRewritten == (expectElided ? 2 : 0),
        std::string(label) + ": fp80 cross-block double push rewrite count");
  check(countLoadsOf(*caller, rdi) == (expectElided ? 0 : 2),
        std::string(label) + ": fp80 cross-block push register reads");
  check(countI80Stores(*caller) == 1,
        std::string(label) + ": i80 store to the long double slot is kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        std::string(label) + ": @RSP updates are preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        std::string(label) + ": module verifies after the pass");
}

// 正例：双 push 后菱形分支（分支块只写 @RDX），汇合块 store i80，
// 两条 push 被跨块识别消除。
void testFp80DoublePushCrossBlockDiamondElided() {
  checkFp80CrossBlockCase(/*badBranch=*/false, /*expectElided=*/true,
                          "fp80 cross-block diamond");
}

// 负例：分支块在 store i80 前读取该栈槽，必须保守拒绝，两条 push 保留。
void testFp80DoublePushCrossBlockSlotReadKept() {
  checkFp80CrossBlockCase(/*badBranch=*/true, /*expectElided=*/false,
                          "fp80 cross-block slot-read");
}

// ---------------------------------------------------------------------------
// hostid FUN_2890 反例护栏：内部变参 callee 在 stack-frame-rewrite 阶段
// 尚未标 isVarArg()，其静态读集只看到 1 个固定栈实参（D_est=8），按 D_est
// 钉出的 pad 槽落在真实传出栈实参中间，再把对应 push 当补位删掉就会删掉
// 真实实参（并连带把刚返回值的 producer 裁成 void）。两种护栏形态：
//   ① pad 槽夹在两个传出实参 push 之间（正上方紧贴一条到达 call 的 push）；
//   ② pad 槽里装着刚从 call 返回（load @RAX）/局部计算得来的 live 值。
// 任一命中都必须整体保留，合法 pad（入口未定义寄存器读、位于最高槽）仍删。
// ---------------------------------------------------------------------------

void pushValue(llvm::IRBuilder<> &builder, llvm::GlobalVariable *rsp,
               llvm::Value *value) {
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(-8));
  builder.CreateStore(next, rsp);
  builder.CreateStore(
      value,
      builder.CreateIntToPtr(next, llvm::PointerType::get(
                                       builder.getContext(), 0)));
}

llvm::Function *buildVoidProducer(llvm::Module &module,
                                  llvm::StringRef name) {
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()),
                              false);
  llvm::Function *producer = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(module.getContext(), "entry", producer);
  llvm::IRBuilder<> builder(entry);
  builder.CreateRetVoid();
  return producer;
}

// 内部 callee：在唯一返回路径上调用一个标准外部声明，使 ClobberInfo 为其
// 非输出 caller-saved 寄存器给出 MustExternalClobber 摘要。
llvm::Function *buildExternalCallingProducer(llvm::Module &module,
                                             llvm::StringRef name,
                                             llvm::StringRef externalName) {
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()),
                              false);
  llvm::Function *producer = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(module.getContext(), "entry", producer);
  llvm::IRBuilder<> builder(entry);
  llvm::Function *external = declareExternalVoid(module, externalName);
  builder.CreateCall(external);
  builder.CreateRetVoid();
  return producer;
}

// 反例 1（双护栏同时命中）：照 hostid main 的真实形态
//   call @producer -> %val = load @RAX -> store %val,@R10
//   -> push $0 -> push %val -> push @producer -> call @callee(D_est=8)
// 中间那条 push %val 夹在 push $0 与 push @fn 之间、装着刚返回的 live 值，
// 绝不能当对齐填充删掉；%val 的 load @RAX 必须留在 IR 里。
void testCallsitePadBetweenVarargArgsKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-between-args", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *producer = buildVoidProducer(module, "producer");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "hostid_like_main", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  builder.CreateCall(producer);
  llvm::Value *value = builder.CreateLoad(i64, rax);
  builder.CreateStore(value, r10);
  pushValue(builder, rsp, builder.getInt64(0));
  pushValue(builder, rsp, value);
  pushValue(builder, rsp, builder.CreatePtrToInt(producer, i64));
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 24);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "between-args module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 0,
        "sandwiched live-value push %val must not be rewritten as pad");
  check(summary.ClobberedPadPushesRewritten == 0,
        "sandwiched live-value push %val not rewritten via clobbered path");
  check(summary.PadPushesFound == 0, "no callsite pad push is marked");
  check(summary.PadDefsNonPush == 1, "guard rejects the pad candidate");
  check(countLoadsOf(*caller, rax) == 1,
        "producer return value load @RAX kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "all SP updates kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "between-args module verifies after the pass");
}

// 正例 2：push %val 位于最高槽（上方没有 push），%val 是刚返回的 load @RAX，
// 但 callee 已证 ExactUpperBound（内部非变参、无逃逸/不完整），padStore
// 不进 callee 的读集：可以安全改写为补位 push，死 load @RAX 随之清理。
void testCallsitePadLiveReturnValueRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-live-value", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *producer = buildVoidProducer(module, "producer");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "live_value_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  builder.CreateCall(producer);
  llvm::Value *value = builder.CreateLoad(i64, rax);
  pushValue(builder, rsp, value);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "live-value module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee allows live-value pad push rewrite");
  check(summary.ClobberedPadPushesRewritten == 0,
        "live return-value push not rewritten via clobbered path");
  check(summary.PadDefsNonPush == 0,
        "exact-upper-bound callee skips live-value guard");
  check(countLoadsOf(*caller, rax) == 0,
        "dead producer return value load @RAX removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "live-value module verifies after the pass");
}

// 正例：内部调用 @producer 经外部声明 @ext_helper 在所有返回路径上 clobber
// 非输出 caller-saved 寄存器 R11（ClobberInfo MustExternalClobber），随后
// push %r11 是补位 push，必须识别并改写。
void testCallsitePadNonOutputClobberRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-r11-clobbered", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *producer =
      buildExternalCallingProducer(module, "producer", "ext_helper");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "r11_clobbered_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(producer);
  pushRegister(builder, rsp, r11);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "r11-clobbered module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "R11 clobbered by internal call rewritten as pad");
  check(countLoadsOf(*caller, r11) == 0,
        "R11 pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "r11-clobbered module verifies after the pass");
}

// 正例：菱形两个前驱都先 call @producer（经 @ext_helper 外部声明 clobber R8），
// 再汇合到 push %r8 补位调用点；两条到达路径都终止于 don't-care clobber，
// 补位 push 必须改写。
void testCallsitePadDiamondClobberRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-diamond-r8-clobber", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *producer =
      buildExternalCallingProducer(module, "producer", "ext_helper");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "diamond_r8_clobber_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", caller);
  llvm::BasicBlock *right = llvm::BasicBlock::Create(context, "right", caller);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(true), left, right);
  builder.SetInsertPoint(left);
  builder.CreateCall(producer);
  builder.CreateBr(join);
  builder.SetInsertPoint(right);
  builder.CreateCall(producer);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  pushRegister(builder, rsp, r8);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "diamond-r8-clobber module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "R8 clobbered on both diamond predecessors rewritten as pad");
  check(countLoadsOf(*caller, r8) == 0,
        "R8 pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "diamond-r8-clobber module verifies after the pass");
}

// 正例：菱形一条分支有真实局部写 @R11，另一条分支只有 @producer clobber；
// callee 已证 ExactUpperBound 时不再受 live 值护栏阻塞，补位 push 改写。
void testCallsitePadDiamondLocalWriteRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-diamond-write-kept", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *producer = buildVoidProducer(module, "producer");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "diamond_local_write_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *writeBranch =
      llvm::BasicBlock::Create(context, "write", caller);
  llvm::BasicBlock *cleanBranch =
      llvm::BasicBlock::Create(context, "clean", caller);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(true), writeBranch, cleanBranch);
  builder.SetInsertPoint(writeBranch);
  builder.CreateCall(producer);
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), rdi);
  builder.CreateStore(value, r11);
  builder.CreateBr(join);
  builder.SetInsertPoint(cleanBranch);
  builder.CreateCall(producer);
  builder.CreateBr(join);
  builder.SetInsertPoint(join);
  pushRegister(builder, rsp, r11);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "diamond-local-write module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee rewrites diamond local-value pad push");
  check(summary.PadDefsNonPush == 0,
        "exact-upper-bound callee skips diamond live-value guard");
  check(countLoadsOf(*caller, r11) == 0,
        "diamond pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "diamond-local-write module verifies after the pass");
}

// 正例：RBX 是 callee-saved，store @RBX 的 live 定义位于 @producer 之前；
// callee 已证 ExactUpperBound 时补位 push 仍可安全改写。
void testCallsitePadCalleeSavedLocalWriteRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-write-kept", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *producer = buildVoidProducer(module, "producer");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "callee_saved_write_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), rdi);
  builder.CreateStore(value, rbx);
  builder.CreateCall(producer);
  pushRegister(builder, rsp, rbx);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "callee-saved-write module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee rewrites callee-saved-value pad push");
  check(summary.PadDefsNonPush == 0,
        "exact-upper-bound callee skips callee-saved live-value guard");
  check(countLoadsOf(*caller, rbx) == 0,
        "callee-saved pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "callee-saved-write module verifies after the pass");
}

// 正例：内部叶子 @leaf_preserves_r11 不写 R11；callee 已证 ExactUpperBound
// 时补位 push 不再受 live 值护栏阻塞，改写并清理死 load @R11。
void testCallsitePadFipaRaPreservedLeafRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fira-preserved-leaf", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *leaf = buildVoidProducer(module, "leaf_preserves_r11");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fira_preserved_leaf_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), rdi);
  builder.CreateStore(value, r11);
  builder.CreateCall(leaf);
  pushRegister(builder, rsp, r11);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "fira-preserved-leaf module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee rewrites preserved-leaf pad push");
  check(summary.PadDefsNonPush == 0,
        "exact-upper-bound callee skips preserved-leaf live-value guard");
  check(countLoadsOf(*caller, r11) == 0,
        "preserved-leaf pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "fira-preserved-leaf module verifies after the pass");
}

// 正例：入口 push %rdi（RDI 在 Abi.Inputs 中）在已证 ExactUpperBound 的
// 内部非变参 callee 上可作为 16B 对齐补位 push 改写。
void testCallsitePadEntryAbiInputRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-entry-abi-input", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "entry_abi_input_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, rdi);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "entry-abi-input module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee rewrites entry ABI input pad push");
  check(summary.PadDefsNonPush == 0,
        "exact-upper-bound callee skips entry ABI input live-value guard");
  check(countLoadsOf(*caller, rdi) == 0,
        "entry ABI input register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "entry-abi-input module verifies after the pass");
}

// 正例：入口 push %r11（R11 不在 Abi.Inputs、非 callee-saved、非 SP），入口
// 值必未定义，补位 push 必须识别并改写。
void testCallsitePadEntryNonInputRewritten() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-entry-non-input", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "entry_non_input_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r11);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "entry-non-input module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "entry undefined non-input register push rewritten as pad");
  check(countLoadsOf(*caller, r11) == 0,
        "entry non-input pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "entry-non-input module verifies after the pass");
}

// 正例：间接调用后的 push %r11 在已证 ExactUpperBound 的内部 callee 上
// 仍可改写为纯对齐补位（不依赖间接调用 clobber 结论）。
void testCallsitePadIndirectCallClobberRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-indirect-call", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::PointerType *fnPtrType = llvm::PointerType::get(context, 0);
  auto *fpGlobal = new llvm::GlobalVariable(
      module, fnPtrType, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantPointerNull::get(fnPtrType), "indirect_fp");
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "indirect_call_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *fp = builder.CreateLoad(fnPtrType, fpGlobal);
  builder.CreateCall(type, fp);
  pushRegister(builder, rsp, r11);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "indirect-call module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee rewrites pad push after indirect call");
  check(summary.PadDefsNonPush == 0,
        "exact-upper-bound callee skips live-value guard");
  check(countLoadsOf(*caller, r11) == 0,
        "indirect-call pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "indirect-call module verifies after the pass");
}

// 正例：外部 @strlen 返回后 load @RAX 的 live 值写入最高补位槽，callee
// 已证 ExactUpperBound 时仍可改写并清理死 load @RAX。
void testCallsitePadExternalRaxReturnValueRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-external-rax-return", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *strlenFn = declareExternalVoid(module, "strlen");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "external_rax_return_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(strlenFn);
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), rax);
  pushValue(builder, rsp, value);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "external-rax-return module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee rewrites external return-value pad push");
  check(summary.ClobberedPadPushesRewritten == 0,
        "external RAX return push not rewritten via clobbered path");
  check(countLoadsOf(*caller, rax) == 0,
        "external call return value dead load @RAX removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "external-rax-return module verifies after the pass");
}

// 正例：@helper_may_clobber 只有 MayExternalClobber，其前的 store @R11
// 仍是 live 定义；callee 已证 ExactUpperBound 后 push %r11 改写为补位。
void testCallsitePadMayExternalClobberInternalRewrittenForExactCallee() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-may-external-clobber-internal", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *extHelper = declareExternalVoid(module, "ext_helper");

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *helper = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "helper_may_clobber", module);
  llvm::BasicBlock *helperEntry =
      llvm::BasicBlock::Create(context, "entry", helper);
  llvm::BasicBlock *helperReturn =
      llvm::BasicBlock::Create(context, "return", helper);
  llvm::BasicBlock *helperCall =
      llvm::BasicBlock::Create(context, "call_ext", helper);
  llvm::IRBuilder<> helperBuilder(helperEntry);
  helperBuilder.CreateCondBr(helperBuilder.getInt1(true), helperReturn,
                             helperCall);
  helperBuilder.SetInsertPoint(helperReturn);
  helperBuilder.CreateRetVoid();
  helperBuilder.SetInsertPoint(helperCall);
  helperBuilder.CreateCall(extHelper);
  helperBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage,
      "may_external_clobber_internal_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *pushBlock =
      llvm::BasicBlock::Create(context, "push_bb", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateLoad(builder.getInt64Ty(), rdi);
  builder.CreateStore(value, r11);
  builder.CreateCall(helper);
  builder.CreateBr(pushBlock);
  builder.SetInsertPoint(pushBlock);
  pushRegister(builder, rsp, r11);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "may-external-clobber-internal module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 1,
        "exact-upper-bound callee rewrites MayExternalClobber pad push");
  check(summary.ClobberedPadPushesRewritten == 0,
        "MayExternalClobber candidate not rewritten via clobbered path");
  check(summary.PadDefsNonPush == 0,
        "exact-upper-bound callee skips MayExternalClobber live-value guard");
  check(countLoadsOf(*caller, r11) == 0,
        "MayExternalClobber candidate dead load @R11 removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "may-external-clobber-internal module verifies after the pass");
}

// 反例 3（仅夹层护栏命中）：候选槽装的是入口未定义 load @R10（如合法补位
// 的值形态），但它夹在 push $0 与 push $1 两个传出实参 push 之间，正上方
// 紧贴着一条 push，说明它不是最高槽的对齐填充，必须保留。
void testCallsitePadSandwichedEntryValueKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-sandwiched-entry", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "sandwiched_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushConstant(builder, rsp, 0);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 1);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 24);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "sandwiched-entry module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.PadPushesRewritten == 0,
        "sandwiched entry-value push must not be rewritten as pad");
  check(summary.ClobberedPadPushesRewritten == 0,
        "sandwiched entry-value push not rewritten via clobbered path");
  check(summary.PadDefsNonPush == 1, "sandwich guard rejects the candidate");
  check(countLoadsOf(*caller, r10) == 1,
        "sandwiched push register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "sandwiched-entry module verifies after the pass");
}

// 反例 4（callee 侧护栏）：callee 只有 XMM 变参序言保存区（AL 测试 +
// xmm0..3 按 16B 步长保存、0 个 GP spill，FUN_2890 形态），静态读集
// 只看得到 [rsp+8] 一个栈实参 → D_est=8。必须在 D 计算阶段就把该
// callee 标成变参并整体跳过（SkippedVariadicCallee），合法形态的调用
// 点补位 push 随之保留。
void testVarargPrologueCalleePadSkipped() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-xmm-vararg-callee", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *zmm0 = createRegisterGlobal(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createRegisterGlobal(module, "ZMM1");
  llvm::GlobalVariable *zmm2 = createRegisterGlobal(module, "ZMM2");
  llvm::GlobalVariable *zmm3 = createRegisterGlobal(module, "ZMM3");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "xmm_vararg_callee", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::BasicBlock *saveXmm =
      llvm::BasicBlock::Create(context, "save_xmm", callee);
  llvm::BasicBlock *merge = llvm::BasicBlock::Create(context, "merge", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Function *alRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, pointerType, llvm::Type::getInt8Ty(context), 64, 8);
  llvm::Value *al = builder.CreateCall(alRead, {rax, builder.getInt64(0)});
  llvm::Value *noXmm =
      builder.CreateICmpEQ(al, builder.getInt8(0));
  builder.CreateCondBr(noXmm, merge, saveXmm);

  builder.SetInsertPoint(saveXmm);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  int xmmIndex = 0;
  for (auto *zmm : {zmm0, zmm1, zmm2, zmm3}) {
    int index = xmmIndex++;
    llvm::Value *value = builder.CreateLoad(i64, zmm);
    // 保存区按寄存器序号升序排列：xmm0 在最低地址（-56），逐个 +16。
    llvm::Value *slot = builder.CreateAdd(
        sp, builder.getInt64(-56 + 16 * static_cast<int64_t>(index)));
    builder.CreateStore(value,
                        builder.CreateIntToPtr(slot, pointerType));
  }
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *mergeSp = builder.CreateLoad(i64, rsp);
  llvm::Value *argSlot = builder.CreateAdd(mergeSp, builder.getInt64(8));
  builder.CreateLoad(i64, builder.CreateIntToPtr(argSlot, pointerType));
  builder.CreateRetVoid();

  // 合法补位形态的调用点（buildCaller）：push %r10（补位候选）+ push $0。
  llvm::Function *caller =
      buildCaller(module, rsp, r10, r11, "xmm_vararg_callee");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "xmm-vararg module verifies before the pass");

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.SkippedVariadicCallee >= 1,
        "XMM-only vararg prologue callee detected as variadic");
  check(summary.PadPushesRewritten == 0,
        "pad push to suspected-internal-vararg callee kept");
  check(countLoadsOf(*caller, r10) == 1,
        "pad push register read kept for vararg-prologue callee");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "xmm-vararg module verifies after the pass");
}

// 正例（Os/b2sum::FUN_795c 形态）：入口 6 个 callee-saved push 之后
// `push %rax` 分配 8 字节局部槽，随后 `mov %rsp,%rcx; call @callee` 把槽
// 地址作为输出参数传给 callee，分支后的 `mov (%rsp),%r13` 读取已初始化
// 的槽。push %rax 的入口 RAX store 必须删除，RSP -= 8 分配保持不变。
void testPrologueRaxPadEscapedToCall() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-rax-escaped", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *callee = createEmptyVoidCallee(module, "callee0");

  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_rax_escaped",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loadBlock =
      llvm::BasicBlock::Create(context, "bb_load", function);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "bb_exit", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushFUN795cCalleeSavedPrologue(builder, rsp, rbp, r15, r14, r13, r12,
                                 rbx);
  pushRegister(builder, rsp, rax);
  // mov %rsp, %rcx
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  builder.CreateStore(sp, rcx);
  builder.CreateCall(callee);
  builder.CreateCondBr(builder.getInt1(true), loadBlock, exitBlock);

  builder.SetInsertPoint(loadBlock);
  // mov (%rsp), %r13：读取被 callee 初始化后的局部槽。
  llvm::Value *spAfterCall = builder.CreateLoad(i64, rsp);
  llvm::Value *loaded = builder.CreateLoad(
      i64, builder.CreateIntToPtr(spAfterCall, pointerType));
  builder.CreateStore(loaded, r13);
  builder.CreateBr(exitBlock);

  builder.SetInsertPoint(exitBlock);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-escaped module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "escaped prologue %rax pad found");
  check(summary.ProloguePadsRewritten == 1,
        "escaped prologue %rax pad store rewritten");
  check(summary.PairUnmarkedPushes == 0,
        "post-call slot load does not unmark the entry %rax pad");
  check(countLoadsOf(*function, rax) == 0,
        "entry RAX register read removed from prologue push");
  check(countStoresTo(*function, rcx) == 1,
        "call argument setup through @RCX kept");
  check(countStoresTo(*function, r13) == 1,
        "post-call slot load into @R13 kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "stack frame height and @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-escaped module verifies after the pass");
}

// 反例 1a：变参序言前的 `push %rax`（AL 测试 + XMM-only 保存区），即使
// 槽地址传给 call 且 call 之后再读，也不能删除入口 RAX store。
void testPrologueRaxPadVarargPrologueKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-rax-vararg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *xmm0 = createRegisterGlobal(module, "XMM0");
  llvm::GlobalVariable *xmm1 = createRegisterGlobal(module, "XMM1");
  llvm::GlobalVariable *xmm2 = createRegisterGlobal(module, "XMM2");
  llvm::GlobalVariable *xmm3 = createRegisterGlobal(module, "XMM3");
  attachAbi(module);
  llvm::Function *callee = createEmptyVoidCallee(module, "callee0");

  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_rax_vararg",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushFUN795cCalleeSavedPrologue(builder, rsp, rbp, r15, r14, r13, r12,
                                 rbx);
  pushRegister(builder, rsp, rax);
  // test %al, %al：变参序言读取 AL 作为 XMM 参数计数。
  llvm::Function *alRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, pointerType, builder.getInt8Ty(), 64, 8);
  llvm::Value *al = builder.CreateCall(alRead, {rax, builder.getInt64(0)});
  (void)al;
  // XMM-only 保存区：xmm0..3 按 16B 步长写入同一段 EntrySP 保存区。
  llvm::Value *saveSp = builder.CreateLoad(i64, rsp);
  llvm::GlobalVariable *xmms[] = {xmm0, xmm1, xmm2, xmm3};
  for (int index = 0; index < 4; ++index) {
    llvm::Value *slot = builder.CreateAdd(
        saveSp, builder.getInt64(-64 + 16 * static_cast<int64_t>(index)));
    llvm::Value *xmmValue = builder.CreateLoad(i64, xmms[index]);
    builder.CreateStore(
        xmmValue, builder.CreateIntToPtr(slot, pointerType));
  }
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  builder.CreateStore(sp, rcx);
  builder.CreateCall(callee);
  llvm::Value *spAfterCall = builder.CreateLoad(i64, rsp);
  llvm::Value *loaded = builder.CreateLoad(
      i64, builder.CreateIntToPtr(spAfterCall, pointerType));
  builder.CreateStore(loaded, r13);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-vararg module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "vararg-prologue %rax pad still found");
  check(summary.ProloguePadsRewritten == 0,
        "vararg-prologue %rax pad push kept");
  check(summary.PairUnmarkedPushes >= 1,
        "vararg-prologue guard keeps the %rax push store");
  check(countLoadsOf(*function, rax) == 1,
        "vararg-prologue entry RAX register read kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "vararg-prologue @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-vararg module verifies after the pass");
}

// 反例 1b：显式 !notdec.vararg 标记的函数，入口 %rax 补位 store 绝不移除。
void testPrologueRaxPadVarargMetadataKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-rax-vararg-md", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  attachAbi(module);
  llvm::Function *callee = createEmptyVoidCallee(module, "callee0");

  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_rax_vararg_md",
      module);
  function->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "1")}));
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushFUN795cCalleeSavedPrologue(builder, rsp, rbp, r15, r14, r13, r12,
                                 rbx);
  pushRegister(builder, rsp, rax);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  builder.CreateStore(sp, rcx);
  builder.CreateCall(callee);
  llvm::Value *spAfterCall = builder.CreateLoad(i64, rsp);
  llvm::Value *loaded = builder.CreateLoad(
      i64, builder.CreateIntToPtr(spAfterCall, pointerType));
  builder.CreateStore(loaded, r13);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-vararg-md module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "metadata-marked vararg prologue %rax pad still found");
  check(summary.ProloguePadsRewritten == 0,
        "metadata-marked vararg %rax push kept");
  check(summary.PairUnmarkedPushes >= 1,
        "metadata-marked vararg guard keeps the push store");
  check(countLoadsOf(*function, rax) == 1,
        "metadata-marked vararg entry RAX register read kept");
}

// 反例 2a：ABI 整型入参寄存器 `push %rdi`（而非 RAX）绝不能被新规则删除。
void testPrologueRaxPadAbiArgumentRegisterKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-rdi-escaped", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  attachAbi(module);
  llvm::Function *callee = createEmptyVoidCallee(module, "callee0");

  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_rdi_escaped",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushFUN795cCalleeSavedPrologue(builder, rsp, rbp, r15, r14, r13, r12,
                                 rbx);
  pushRegister(builder, rsp, rdi);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  builder.CreateStore(sp, rcx);
  builder.CreateCall(callee);
  llvm::Value *spAfterCall = builder.CreateLoad(i64, rsp);
  llvm::Value *loaded = builder.CreateLoad(
      i64, builder.CreateIntToPtr(spAfterCall, pointerType));
  builder.CreateStore(loaded, r13);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rdi-escaped module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "prologue %rdi pad still found");
  check(summary.ProloguePadsRewritten == 0,
        "ABI argument register %rdi prologue push kept");
  check(summary.PairUnmarkedPushes >= 1,
        "ABI argument register guard keeps the %rdi push store");
  check(countLoadsOf(*function, rdi) == 1,
        "prologue %rdi register read kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "prologue %rdi @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rdi-escaped module verifies after the pass");
}

// 反例 2b：入口 RAX 被局部计算（partial_write 低 32 位）改写后再
// `push %rax`，store 的不是未修改入口 RAX，绝不能被新规则删除。
void testPrologueRaxPadLocallyModifiedRaxKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-rax-modified", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  attachAbi(module);
  llvm::Function *callee = createEmptyVoidCallee(module, "callee0");

  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_rax_modified",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushFUN795cCalleeSavedPrologue(builder, rsp, rbp, r15, r14, r13, r12,
                                 rbx);
  // 局部计算改写 RAX 低 32 位，之后 push %rax 存入的是新值。
  partialWriteLow32(builder, rax, 42);
  pushRegister(builder, rsp, rax);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  builder.CreateStore(sp, rcx);
  builder.CreateCall(callee);
  llvm::Value *spAfterCall = builder.CreateLoad(i64, rsp);
  llvm::Value *loaded = builder.CreateLoad(
      i64, builder.CreateIntToPtr(spAfterCall, pointerType));
  builder.CreateStore(loaded, r13);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-modified module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "locally-modified prologue %rax pad still found");
  check(summary.ProloguePadsRewritten == 0,
        "locally-modified RAX push store kept");
  check(summary.PairUnmarkedPushes >= 1,
        "modified-RAX guard keeps the prologue push store");
  check(countLoadsOf(*function, rax) == 1,
        "locally-modified prologue RAX register read kept");
}

// 反例 3：槽在可能初始化它的 call / 局部 store 之前就被直接 load 读取，
// 读取的是入口 RAX 值，绝不能被当成未初始化局部槽删除 push store。
void testPrologueRaxPadReadBeforeInitializationKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-prologue-rax-read-before-init",
                      context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  attachAbi(module);
  llvm::Function *callee = createEmptyVoidCallee(module, "callee0");

  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "prologue_rax_read_before_init",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushFUN795cCalleeSavedPrologue(builder, rsp, rbp, r15, r14, r13, r12,
                                 rbx);
  pushRegister(builder, rsp, rax);
  // mov (%rsp), %r13：在 call / 局部 store 初始化槽之前直接读取。
  llvm::Value *spBeforeCall = builder.CreateLoad(i64, rsp);
  llvm::Value *earlyLoaded = builder.CreateLoad(
      i64, builder.CreateIntToPtr(spBeforeCall, pointerType));
  builder.CreateStore(earlyLoaded, r13);
  builder.CreateStore(spBeforeCall, rcx);
  builder.CreateCall(callee);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-read-before-init module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*function, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ProloguePadsFound == 1,
        "read-before-init %rax pad still found");
  check(summary.ProloguePadsRewritten == 0,
        "read-before-init %rax push store kept");
  check(summary.PairUnmarkedPushes >= 1,
        "read-before-init guard keeps the prologue push store");
  check(countLoadsOf(*function, rax) == 1,
        "read-before-init entry RAX register read kept");
  check(countStoresTo(*function, rsp) == rspStoresBefore,
        "read-before-init @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "prologue-rax-read-before-init module verifies after the pass");
}

// 构造一个调用点：最高槽 push 活值（liveReg），其下 push $0 作为真实栈实参，
// 上方没有其它 push、传出区不逃逸、调用后无活读。
llvm::Function *buildLivePadPushCaller(llvm::Module &module,
                                       llvm::GlobalVariable *rsp,
                                       llvm::GlobalVariable *liveReg,
                                       llvm::StringRef name,
                                       llvm::StringRef calleeName) {
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()),
                                       false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(module.getContext(), "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, liveReg);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction(calleeName));
  addStackPointer(builder, rsp, 16);
  builder.CreateRetVoid();
  return caller;
}

// 追加在 callee 返回前的构造辅助：在现有 terminator 前插入指令。
llvm::Instruction *entryTerminator(llvm::Function *function) {
  return function->getEntryBlock().getTerminator();
}

// 正例（精确上界放宽）：内部非变参精确上界 D=8 callee，调用点分别用活入口
// Abi.Inputs（R9）、MayExternalClobber（R11）与局部计算值做最高槽对齐 push，
// 均必须识别并改写为 pad push。
void testCallsitePadExactUpperBoundLiveValuesRewritten() {
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-exact-r9", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    attachAbiWithRegisterInputs(module, {"RDI", "R9"});
    buildCallee(module, rsp);
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "exact_r9_caller", "callee");

    check(!llvm::verifyModule(module, &llvm::errs()),
          "exact-r9 module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.PadPushesRewritten == 1,
          "exact-upper-bound callee allows entry ABI input R9 pad push");
    check(summary.PadDefsNonPush == 0,
          "exact-upper-bound callee skips R9 live-value guard");
    check(countLoadsOf(*caller, r9) == 0,
          "exact R9 pad register read removed");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "exact-r9 module verifies after the pass");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-exact-may-clobber", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    (void)createRegisterGlobal(module, "RDI");
    attachAbi(module);
    buildCallee(module, rsp);
    llvm::Function *mayHelper = buildMayClobberHelper(module, "may_helper");

    auto *type = llvm::FunctionType::get(
        llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "exact_may_clobber_caller",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(mayHelper);
    pushRegister(builder, rsp, r11);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(module.getFunction("callee"));
    addStackPointer(builder, rsp, 16);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          "exact-may-clobber module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.PadPushesRewritten == 1,
          "exact-upper-bound callee allows MayExternalClobber R11 pad push");
    check(summary.PadDefsNonPush == 0,
          "exact-upper-bound callee skips R11 live-value guard");
    check(countLoadsOf(*caller, r11) == 0,
          "exact R11 pad register read removed");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "exact-may-clobber module verifies after the pass");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-exact-local-value", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    buildCallee(module, rsp);

    auto *type = llvm::FunctionType::get(
        llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "exact_local_value_caller",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *base = builder.CreateLoad(builder.getInt64Ty(), rdi);
    llvm::Value *computed = builder.CreateAdd(base, builder.getInt64(7));
    pushValue(builder, rsp, computed);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(module.getFunction("callee"));
    addStackPointer(builder, rsp, 16);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          "exact-local-value module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.PadPushesRewritten == 1,
          "exact-upper-bound callee allows local computed-value pad push");
    check(summary.PadDefsNonPush == 0,
          "exact-upper-bound callee skips local live-value guard");
    check(countLoadsOf(*caller, rdi) == 0,
          "dead local computed chain load @RDI removed");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "exact-local-value module verifies after the pass");
  }
}

// 负例 1：GCC 纯整型三元组内部变参 callee（无 fp_offset / XMM / AL 测试，
// hostid::FUN_2890 形态）：pre-frame 统一检测器必须判为变参，绝不误删真实
// 传出栈实参。
void testPreFrameIntegerOnlyVarArgCalleePadSkipped() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-integer-only-vararg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *saveRegs[5] = {
      createRegisterGlobal(module, "RSI"), createRegisterGlobal(module, "RDX"),
      createRegisterGlobal(module, "RCX"), createRegisterGlobal(module, "R8"),
      r9};
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "integer_only_vararg_callee", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *entrySp = builder.CreateLoad(i64, rsp);
  for (int index = 1; index <= 5; ++index) {
    llvm::Value *saved = builder.CreateLoad(i64, saveRegs[index - 1]);
    llvm::Value *addr =
        builder.CreateAdd(entrySp, builder.getInt64(-400 + 8 * index));
    builder.CreateStore(saved, builder.CreateIntToPtr(addr, pointerType));
  }
  // va_list @ entrySp-24：gp_offset=8*k (k=1)，overflow=EntrySP+8，
  // reg_save_area=local_save_area=EntrySP-400；无 fp_offset/XMM/AL 测试。
  builder.CreateStore(builder.getInt32(8),
                      builder.CreateIntToPtr(
                          builder.CreateAdd(entrySp, builder.getInt64(-24)),
                          pointerType));
  builder.CreateStore(
      builder.CreateAdd(entrySp, builder.getInt64(8)),
      builder.CreateIntToPtr(
          builder.CreateAdd(entrySp, builder.getInt64(-16)), pointerType));
  builder.CreateStore(
      builder.CreateAdd(entrySp, builder.getInt64(-400)),
      builder.CreateIntToPtr(
          builder.CreateAdd(entrySp, builder.getInt64(-8)), pointerType));
  // 静态只读到 [EntrySP+8]：若漏判变参，D_est 会是 8。
  builder.CreateLoad(
      i64, builder.CreateIntToPtr(
               builder.CreateAdd(entrySp, builder.getInt64(8)), pointerType));
  builder.CreateRetVoid();

  llvm::Function *caller = buildLivePadPushCaller(
      module, rsp, r9, "integer_only_caller", "integer_only_vararg_callee");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "integer-only vararg module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  check(summary.SkippedVariadicCallee >= 1,
        "integer-only GCC triple callee detected as variadic");
  check(summary.PadPushesRewritten == 0,
        "integer-only vararg callee real stack arg push kept");
  check(countLoadsOf(*caller, r9) == 1,
        "integer-only vararg callee live pad-register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "integer-only vararg module verifies after the pass");
}

// 负例 2：Clang 22 打包 i64 (gp_offset | fp_offset<<32) 内部变参 callee：
// 判为变参，绝不误删真实传出栈实参。
void testPreFramePackedGpFpVarArgCalleePadSkipped() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-packed-gp-fp-vararg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::GlobalVariable *r8Save = createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "packed_gp_fp_vararg_callee", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *entrySp = builder.CreateLoad(i64, rsp);
  // 连续 GP 保存槽 R8/R9（index 4/5），save area base=EntrySP-256。
  llvm::Value *savedR8 = builder.CreateLoad(i64, r8Save);
  builder.CreateStore(
      savedR8,
      builder.CreateIntToPtr(
          builder.CreateAdd(entrySp, builder.getInt64(-224)), pointerType));
  llvm::Value *savedR9 = builder.CreateLoad(i64, r9);
  builder.CreateStore(
      savedR9,
      builder.CreateIntToPtr(
          builder.CreateAdd(entrySp, builder.getInt64(-216)), pointerType));
  // 打包 i64 store：gp_offset=16，fp_offset=48；无 i32 对、无 XMM/AL。
  const uint64_t packed = (uint64_t{48} << 32) | uint64_t{16};
  builder.CreateStore(
      builder.getInt64(packed),
      builder.CreateIntToPtr(
          builder.CreateAdd(entrySp, builder.getInt64(-24)), pointerType));
  // 静态只读到 [EntrySP+8]：若漏判变参，D_est 会是 8。
  builder.CreateLoad(
      i64, builder.CreateIntToPtr(
               builder.CreateAdd(entrySp, builder.getInt64(8)), pointerType));
  builder.CreateRetVoid();

  llvm::Function *caller = buildLivePadPushCaller(
      module, rsp, r9, "packed_gp_fp_caller", "packed_gp_fp_vararg_callee");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "packed gp/fp vararg module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  check(summary.SkippedVariadicCallee >= 1,
        "packed i64 gp/fp callee detected as variadic");
  check(summary.PadPushesRewritten == 0,
        "packed vararg callee real stack arg push kept");
  check(countLoadsOf(*caller, r9) == 1,
        "packed vararg callee live pad-register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "packed gp/fp vararg module verifies after the pass");
}

// 负例 3：内部 callee 含间接尾调用、未知外部尾调用或 sp->Offset != 0 的
// 自递归尾调用 -> Incomplete=true、ExactUpperBound=false，保持保守拒绝。
void testCalleeTailCallCompletenessMarksIncomplete() {
  auto runCase = [](llvm::StringRef name, auto &&addTailCall) {
    const std::string caseName = name.str();
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-tail-" + caseName, context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee =
        buildCalleeWithStackBytes(module, rsp, caseName, 8);
    addTailCall(module, callee);
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, caseName + "_caller", caseName);
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " tail-call module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedIncompleteStackInputs >= 1,
          caseName + " tail call marks callee incomplete");
    check(summary.PadPushesRewritten == 0,
          caseName + " tail call keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          caseName + " tail call live pad-register read kept");
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " tail-call module verifies after the pass");
  };

  runCase("indirect_tail", [](llvm::Module &module, llvm::Function *callee) {
    llvm::IRBuilder<> builder(entryTerminator(callee));
    llvm::PointerType *fnPtrType =
        llvm::PointerType::get(module.getContext(), 0);
    auto *fpGlobal = new llvm::GlobalVariable(
        module, fnPtrType, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantPointerNull::get(fnPtrType), "tail_fp");
    llvm::Value *fp = builder.CreateLoad(fnPtrType, fpGlobal);
    auto *tailCall = builder.CreateCall(
        llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()),
                                false),
        fp);
    tailCall->setTailCall(true);
  });

  runCase("unknown_external_tail",
          [](llvm::Module &module, llvm::Function *callee) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Function *external =
                declareExternalVoid(module, "pad_unknown_tail_external");
            auto *tailCall = builder.CreateCall(external);
            tailCall->setTailCall(true);
          });

  runCase("self_recursive_offset_tail",
          [](llvm::Module &module, llvm::Function *callee) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
            llvm::Value *sp = builder.CreateLoad(builder.getInt64Ty(), rsp);
            builder.CreateStore(
                builder.CreateAdd(sp, builder.getInt64(8)), rsp);
            auto *tailCall = builder.CreateCall(callee);
            tailCall->setTailCall(true);
          });
}

// M3 回归：外部尾调用原型 FixedArgs=2 但没有 TypedParams 类型表时，不能
// 按“全 GP 且 <=6 参”低估为 0 栈参，必须标 Incomplete 保守拒绝。
void testCalleeExternalTailCallWithoutTypedParamsMarksIncomplete() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-ext-tail-untyped", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *callee =
      buildCalleeWithStackBytes(module, rsp, "untyped_tail_callee", 8);
  llvm::Function *external = declareExternalVoid(module, "untyped_tail_ext");
  {
    llvm::IRBuilder<> builder(entryTerminator(callee));
    llvm::CallInst *tailCall = builder.CreateCall(external);
    tailCall->setTailCall(true);
  }
  llvm::Function *caller = buildLivePadPushCaller(
      module, rsp, r9, "untyped_tail_caller", "untyped_tail_callee");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "untyped-tail module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.FixedArgs = 2;
  options.ExternalPrototypes["untyped_tail_ext"] = prototype;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  check(summary.SkippedIncompleteStackInputs >= 1,
        "untyped external tail prototype marks callee incomplete");
  check(summary.PadPushesRewritten == 0,
        "untyped external tail prototype keeps real stack arg push");
  check(countLoadsOf(*caller, r9) == 1,
        "untyped external tail prototype keeps live pad-register read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "untyped-tail module verifies after the pass");
}

// 负例 4：内部 callee 将 EntrySP+8 作为 i64 存入本地槽或非 SP/RBP 寄存器
// -> Escaped=true、ExactUpperBound=false，保持保守拒绝。
void testCalleeIntegerEntryStackPointerEscapeMarksEscaped() {
  auto runCase = [](llvm::StringRef name, auto &&addStore) {
    const std::string caseName = name.str();
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-escape-" + caseName, context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee =
        buildCalleeWithStackBytes(module, rsp, caseName, 8);
    addStore(module, callee);
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, caseName + "_caller", caseName);
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " escape module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedEscapedCallee >= 1,
          caseName + " integer stack-arg escape marks callee escaped");
    check(summary.PadPushesRewritten == 0,
          caseName + " escape keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          caseName + " escape live pad-register read kept");
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " escape module verifies after the pass");
  };

  runCase("local_slot", [](llvm::Module &module, llvm::Function *callee) {
    llvm::IRBuilder<> builder(entryTerminator(callee));
    llvm::Type *i64 = builder.getInt64Ty();
    auto *pointerType = llvm::PointerType::get(module.getContext(), 0);
    llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *stackArgAddr = builder.CreateAdd(sp, builder.getInt64(8));
    llvm::Value *localSlot =
        builder.CreateIntToPtr(builder.CreateAdd(sp, builder.getInt64(-64)),
                               pointerType);
    builder.CreateStore(stackArgAddr, localSlot);
  });

  runCase("non_sp_register",
          [](llvm::Module &module, llvm::Function *callee) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
            llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *stackArgAddr =
                builder.CreateAdd(sp, builder.getInt64(8));
            builder.CreateStore(stackArgAddr, r10);
          });

  runCase("select_local_store",
          [](llvm::Module &module, llvm::Function *callee) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            auto *pointerType =
                llvm::PointerType::get(module.getContext(), 0);
            llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *stackArgAddr =
                builder.CreateAdd(sp, builder.getInt64(8));
            llvm::Value *selected = builder.CreateSelect(
                builder.getTrue(), stackArgAddr, builder.getInt64(0));
            llvm::Value *localSlot = builder.CreateIntToPtr(
                builder.CreateAdd(sp, builder.getInt64(-64)), pointerType);
            builder.CreateStore(selected, localSlot);
          });

  runCase("partial_write_stack_arg",
          [](llvm::Module &module, llvm::Function *callee) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            auto *pointerType =
                llvm::PointerType::get(module.getContext(), 0);
            llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
            llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *stackArgAddr =
                builder.CreateAdd(sp, builder.getInt64(8));
            llvm::Function *partialWrite =
                notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
                    module, pointerType, i64, 64, 64);
            builder.CreateCall(partialWrite,
                               {rax, stackArgAddr, builder.getInt64(0)});
          });

  runCase("atomic_rmw_stack_arg",
          [](llvm::Module &module, llvm::Function *callee) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            llvm::GlobalVariable *rsp = module.getGlobalVariable("RSP");
            auto *atomicSlot = new llvm::GlobalVariable(
                module, i64, false, llvm::GlobalValue::ExternalLinkage,
                nullptr, "escape_atomic_slot");
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *stackArgAddr =
                builder.CreateAdd(sp, builder.getInt64(8));
            builder.CreateAtomicRMW(
                llvm::AtomicRMWInst::Add, atomicSlot, stackArgAddr,
                llvm::MaybeAlign(8),
                llvm::AtomicOrdering::SequentiallyConsistent);
          });
}

// B4 回归：ret i64 (EntrySP+8) 以及经 PHI 汇合后落入本地槽的栈实参地址
// 都必须标 Escaped 保守拒绝。
void testCalleeIntegerEntryStackPointerEscapeReturnAndPhi() {
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-escape-return", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    auto *returnType = llvm::FunctionType::get(i64, false);
    llvm::Function *callee = llvm::Function::Create(
        returnType, llvm::GlobalValue::InternalLinkage,
        "escape_return_callee", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *addr = builder.CreateAdd(sp, builder.getInt64(8));
    (void)builder.CreateLoad(i64, builder.CreateIntToPtr(addr, pointerType));
    builder.CreateRet(addr);

    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "escape_return_caller", "escape_return_callee");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "escape-return module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedEscapedCallee >= 1,
          "ret i64 EntrySP+8 marks callee escaped");
    check(summary.PadPushesRewritten == 0,
          "ret i64 EntrySP+8 keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          "ret i64 EntrySP+8 keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "escape-return module verifies after the pass");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-escape-phi", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *callee = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, "escape_phi_callee",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *left =
        llvm::BasicBlock::Create(context, "left", callee);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(context, "right", callee);
    llvm::BasicBlock *join =
        llvm::BasicBlock::Create(context, "join", callee);
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *sp = entryBuilder.CreateLoad(i64, rsp);
    llvm::Value *addr = entryBuilder.CreateAdd(sp, entryBuilder.getInt64(8));
    (void)entryBuilder.CreateLoad(
        i64, entryBuilder.CreateIntToPtr(addr, pointerType));
    llvm::Value *condition = entryBuilder.CreateICmpNE(
        entryBuilder.CreateLoad(i64, rdi), entryBuilder.getInt64(0));
    entryBuilder.CreateCondBr(condition, left, right);
    llvm::IRBuilder<> leftBuilder(left);
    llvm::Value *leftAddr = leftBuilder.CreateAdd(sp, leftBuilder.getInt64(8));
    leftBuilder.CreateBr(join);
    llvm::IRBuilder<> rightBuilder(right);
    llvm::Value *rightAddr =
        rightBuilder.CreateAdd(sp, rightBuilder.getInt64(8));
    rightBuilder.CreateBr(join);
    llvm::IRBuilder<> joinBuilder(join);
    llvm::PHINode *phi = joinBuilder.CreatePHI(i64, 2);
    phi->addIncoming(leftAddr, left);
    phi->addIncoming(rightAddr, right);
    llvm::Value *localSlot = joinBuilder.CreateIntToPtr(
        joinBuilder.CreateAdd(sp, joinBuilder.getInt64(-64)), pointerType);
    joinBuilder.CreateStore(phi, localSlot);
    joinBuilder.CreateRetVoid();

    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "escape_phi_caller", "escape_phi_callee");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "escape-phi module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedEscapedCallee >= 1,
          "PHI-carried EntrySP+8 store marks callee escaped");
    check(summary.PadPushesRewritten == 0,
          "PHI-carried EntrySP+8 store keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          "PHI-carried EntrySP+8 store keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "escape-phi module verifies after the pass");
  }
}

// B1 回归：基于 EntrySP / @RSP 的动态下标栈读（包括旧的“负基址本地数组
// 豁免”与嵌套正偏移形态）都必须标 Incomplete、保守拒绝，不能凭负基址
// 假设越不过 entry_sp。
void testCalleeDynamicEntryStackPointerReadMarksIncomplete() {
  auto runCase = [](llvm::StringRef name, auto &&buildAddress) {
    const std::string caseName = name.str();
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-dynamic-" + caseName, context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee =
        buildCalleeWithStackBytes(module, rsp, caseName, 8);
    {
      llvm::IRBuilder<> builder(entryTerminator(callee));
      llvm::Type *i64 = builder.getInt64Ty();
      auto *pointerType = llvm::PointerType::get(context, 0);
      llvm::Value *sp = builder.CreateLoad(i64, rsp);
      llvm::Value *index = builder.CreateLoad(i64, rdi);
      llvm::Value *address = buildAddress(builder, sp, index);
      builder.CreateLoad(i64, builder.CreateIntToPtr(address, pointerType));
    }
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, caseName + "_caller", caseName);
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " dynamic module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedIncompleteStackInputs >= 1,
          caseName + " dynamic stack-derived read marks callee incomplete");
    check(summary.PadPushesRewritten == 0,
          caseName + " dynamic stack-derived read keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          caseName + " dynamic stack-derived read keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " dynamic module verifies after the pass");
  };
  runCase("dynamic_stack_arg", [](auto &builder, auto *sp, auto *index) {
    llvm::Value *scaled = builder.CreateShl(index, builder.getInt64(3));
    llvm::Value *base = builder.CreateAdd(sp, builder.getInt64(16));
    return builder.CreateAdd(base, scaled);
  });
  // 旧实现曾按“负基址本地数组”豁免；现在必须保守拒绝。
  runCase("negative_base_local_array", [](auto &builder, auto *sp, auto *index) {
    llvm::Value *scaled = builder.CreateShl(index, builder.getInt64(3));
    llvm::Value *base = builder.CreateAdd(sp, builder.getInt64(-64));
    return builder.CreateAdd(base, scaled);
  });
  runCase("nested_negative_base_positive_inner",
          [](auto &builder, auto *sp, auto *index) {
            llvm::Value *base = builder.CreateAdd(sp, builder.getInt64(-64));
            llvm::Value *scaled =
                builder.CreateShl(index, builder.getInt64(3));
            llvm::Value *inner =
                builder.CreateAdd(scaled, builder.getInt64(80));
            return builder.CreateAdd(base, inner);
          });
  runCase("dynamic_offset_then_negative_const",
          [](auto &builder, auto *sp, auto *index) {
            llvm::Value *base = builder.CreateAdd(sp, index);
            return builder.CreateAdd(base, builder.getInt64(-8));
          });
}

// B2 回归：循环 PHI 诱导指针读与超过 512 节点预算的 @RSP 污点链都必须
// 保守标 Incomplete；环路通过 visited 终止，不能误判为安全。
void testCalleeLoopPhiAndTaintBudgetMarkIncomplete() {
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-loop-phi", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    attachAbi(module);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *callee = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, "loop_phi_callee",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *loop =
        llvm::BasicBlock::Create(context, "loop", callee);
    llvm::BasicBlock *exit =
        llvm::BasicBlock::Create(context, "exit", callee);
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *sp = entryBuilder.CreateLoad(i64, rsp);
    llvm::Value *staticAddr =
        entryBuilder.CreateAdd(sp, entryBuilder.getInt64(8));
    (void)entryBuilder.CreateLoad(
        i64, entryBuilder.CreateIntToPtr(staticAddr, pointerType));
    llvm::Value *base = entryBuilder.CreateAdd(sp, entryBuilder.getInt64(-64));
    entryBuilder.CreateBr(loop);

    llvm::IRBuilder<> loopBuilder(loop);
    llvm::PHINode *phi = loopBuilder.CreatePHI(i64, 2);
    (void)loopBuilder.CreateLoad(i64,
                                 loopBuilder.CreateIntToPtr(phi, pointerType));
    llvm::Value *next = loopBuilder.CreateAdd(phi, loopBuilder.getInt64(16));
    llvm::Value *condition = loopBuilder.CreateICmpSLT(
        next, loopBuilder.getInt64(1024));
    loopBuilder.CreateCondBr(condition, loop, exit);
    phi->addIncoming(base, entry);
    phi->addIncoming(next, loop);
    llvm::IRBuilder<> exitBuilder(exit);
    exitBuilder.CreateRetVoid();

    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "loop_phi_caller", "loop_phi_callee");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "loop-phi module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedIncompleteStackInputs >= 1,
          "loop PHI induction pointer read marks callee incomplete");
    check(summary.PadPushesRewritten == 0,
          "loop PHI induction pointer read keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          "loop PHI induction pointer read keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "loop-phi module verifies after the pass");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-taint-budget", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee =
        buildCalleeWithStackBytes(module, rsp, "taint_budget_callee", 8);
    {
      llvm::IRBuilder<> builder(entryTerminator(callee));
      llvm::Type *i64 = builder.getInt64Ty();
      auto *pointerType = llvm::PointerType::get(context, 0);
      llvm::Value *sp = builder.CreateLoad(i64, rsp);
      llvm::Value *chain = builder.CreateAdd(sp, builder.getInt64(0));
      for (int step = 0; step < 600; ++step) {
        chain = builder.CreateAdd(chain, builder.getInt64(0));
      }
      builder.CreateLoad(i64, builder.CreateIntToPtr(chain, pointerType));
    }
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "taint_budget_caller", "taint_budget_callee");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "taint-budget module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedIncompleteStackInputs >= 1,
          "overflowing @RSP taint budget marks callee incomplete");
    check(summary.PadPushesRewritten == 0,
          "overflowing @RSP taint budget keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          "overflowing @RSP taint budget keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "taint-budget module verifies after the pass");
  }
}

// B3 回归：volatile / atomic load 与从低于 stackShift 起始偏移跨入栈实参区
// 的宽 load 都必须计入 D（而不是被跳过导致 D 低估）。
void testCalleeVolatileAtomicAndWideStackArgReadsCounted() {
  auto runCase = [](llvm::StringRef name, int64_t offset, bool isVolatile,
                    bool isAtomic) {
    const std::string caseName = name.str();
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-" + caseName, context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    attachAbi(module);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *callee = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, caseName, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i64 = builder.getInt64Ty();
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *addr = builder.CreateAdd(sp, builder.getInt64(offset));
    llvm::LoadInst *load = builder.CreateLoad(
        i64, builder.CreateIntToPtr(addr, pointerType));
    if (isVolatile) {
      load->setVolatile(true);
    }
    if (isAtomic) {
      load->setAtomic(llvm::AtomicOrdering::Monotonic);
    }
    builder.CreateRetVoid();

    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, caseName + "_caller", caseName);
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedIncompleteStackInputs == 0,
          caseName + " stack arg read is counted without Incomplete");
    check(summary.PadPushesRewritten == 1,
          caseName + " volatile/atomic/wide stack arg read yields exact D=8");
    check(countLoadsOf(*caller, r9) == 0,
          caseName + " pad-register read removed");
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " module verifies after the pass");
  };
  runCase("volatile_stack_arg", 8, /*isVolatile=*/true, /*isAtomic=*/false);
  runCase("atomic_stack_arg", 8, /*isVolatile=*/false, /*isAtomic=*/true);
  runCase("wide_cross_shift_stack_arg", 4, /*isVolatile=*/false,
          /*isAtomic=*/false);
}

// M2 回归：对齐过的 SP 基址（and rsp, -32 -> RelativeStackPointer）上的
// 访存无法换算回 entry_sp，必须标 Incomplete 保守拒绝。
void testCalleeRelativeStackPointerAccessMarksIncomplete() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-relative-sp", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *callee =
      buildCalleeWithStackBytes(module, rsp, "relative_sp_callee", 8);
  {
    llvm::IRBuilder<> builder(entryTerminator(callee));
    llvm::Type *i64 = builder.getInt64Ty();
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *aligned = builder.CreateAnd(sp, builder.getInt64(-32));
    llvm::Value *addr = builder.CreateAdd(aligned, builder.getInt64(16));
    builder.CreateLoad(i64, builder.CreateIntToPtr(addr, pointerType));
  }
  llvm::Function *caller = buildLivePadPushCaller(
      module, rsp, r9, "relative_sp_caller", "relative_sp_callee");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "relative-sp module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  check(summary.SkippedIncompleteStackInputs >= 1,
        "RelativeStackPointer memory access marks callee incomplete");
  check(summary.PadPushesRewritten == 0,
        "RelativeStackPointer memory access keeps real stack arg push");
  check(countLoadsOf(*caller, r9) == 1,
        "RelativeStackPointer memory access keeps live pad-register read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "relative-sp module verifies after the pass");
}

// M4 回归：非精确外部 callee（noreturn abort，无调用点 hint）上，
// knownDHitAllowsPadStore 仍必须经 padStoreCarriesLiveValue 拒绝 live 值
// 补位 push，不能因为前向布局 noreturn 提前终止就放行。
void testKnownDHitAllowsPadStoreRejectsLiveValueOnNonExactExternal() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-kn-d-live-external", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *abortFn = declareExternalVoid(module, "abort");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "kn_d_live_external_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  subtractDynamicStackPointer(builder, rsp, rax);
  pushRegister(builder, rsp, rdi);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, r12);
  pushRegister(builder, rsp, r13);
  builder.CreateCall(abortFn);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "known-D-live-external module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  check(summary.ClobberedPadPushesRewritten == 0,
        "non-exact external callee still rejects live-value pad push");
  check(countLoadsOf(*caller, rdi) == 1,
        "non-exact external callee keeps live pad-register read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "known-D-live-external module verifies after the pass");
}

// 负例 6：即使 ExactUpperBound == true，夹在传出实参之间的候选 push
// （hasPushAbovePadInOutgoingRun）仍必须拒绝。
void testCallsitePadSandwichedExactCalleeStillKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-sandwiched-exact", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);

  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "sandwiched_exact_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushConstant(builder, rsp, 0);
  pushRegister(builder, rsp, r9);
  pushConstant(builder, rsp, 1);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 24);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "sandwiched-exact module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  check(summary.PadPushesRewritten == 0,
        "sandwiched push rejected even for exact-upper-bound callee");
  check(summary.ClobberedPadPushesRewritten == 0,
        "sandwiched push not rewritten via clobbered path");
  check(summary.PadDefsNonPush == 1,
        "sandwiched guard rejects the exact-callee candidate");
  check(countLoadsOf(*caller, r9) == 1,
        "sandwiched live pad-register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "sandwiched-exact module verifies after the pass");
}

// B4 残余（1）回归：整型 EntrySP 逃逸 BFS 必须穿透未解析 BinaryOperator。
// %b = add(add(sp,8), %idx) 写入本地槽、作为 call 实参或直接返回，都必须
// 保守拒绝，不能改写 live pad push。同时验证明确解回 EntrySP+0 的尾声
// sub(add(sp,8),8) 不会被误伤。
void testCalleeIntegerEscapeTraversesUnresolvedBinary() {
  const auto runCase = [](llvm::StringRef name, auto &&appendUse) {
    const std::string caseName = name.str();
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-binary-escape-" + caseName, context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee =
        buildCalleeWithStackBytes(module, rsp, caseName, 8);
    appendUse(module, callee, rsp, rdi);
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, caseName + "_caller", caseName);
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " binary escape module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedEscapedCallee >= 1 ||
              summary.SkippedIncompleteStackInputs >= 1,
          caseName + " unresolved binary stack-derived escape rejected");
    check(summary.PadPushesRewritten == 0,
          caseName + " unresolved binary escape keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          caseName + " unresolved binary escape keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " binary escape module verifies after the pass");
  };

  runCase("binary_store_local",
          [](llvm::Module &module, llvm::Function *callee,
             llvm::GlobalVariable *rsp, llvm::GlobalVariable *rdi) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            auto *pointerType =
                llvm::PointerType::get(module.getContext(), 0);
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *index = builder.CreateLoad(i64, rdi);
            llvm::Value *stackArgAddr =
                builder.CreateAdd(sp, builder.getInt64(8));
            llvm::Value *dynamicAddr =
                builder.CreateAdd(stackArgAddr, index);
            llvm::Value *localSlot = builder.CreateIntToPtr(
                builder.CreateAdd(sp, builder.getInt64(-64)), pointerType);
            builder.CreateStore(dynamicAddr, localSlot);
          });

  runCase("binary_call_arg",
          [](llvm::Module &module, llvm::Function *callee,
             llvm::GlobalVariable *rsp, llvm::GlobalVariable *rdi) {
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *index = builder.CreateLoad(i64, rdi);
            llvm::Value *dynamicAddr = builder.CreateAdd(
                builder.CreateAdd(sp, builder.getInt64(8)), index);
            llvm::Function *helper = llvm::Function::Create(
                llvm::FunctionType::get(
                    llvm::Type::getVoidTy(module.getContext()), {i64}, false),
                llvm::GlobalValue::ExternalLinkage, "binary_escape_helper",
                module);
            builder.CreateCall(helper, {dynamicAddr});
          });

  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-binary-escape-ret", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::Function *callee = llvm::Function::Create(
        llvm::FunctionType::get(i64, false),
        llvm::GlobalValue::InternalLinkage, "binary_escape_ret", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::IRBuilder<> builder(entry);
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *stackArgAddr = builder.CreateAdd(sp, builder.getInt64(8));
    (void)builder.CreateLoad(
        i64, builder.CreateIntToPtr(stackArgAddr, pointerType));
    llvm::Value *index = builder.CreateLoad(i64, rdi);
    llvm::Value *dynamicAddr = builder.CreateAdd(stackArgAddr, index);
    builder.CreateRet(dynamicAddr);

    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "binary_escape_ret_caller", "binary_escape_ret");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "binary escape ret module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedEscapedCallee >= 1 ||
              summary.SkippedIncompleteStackInputs >= 1,
          "ret of unresolved binary stack-derived address rejected");
    check(summary.PadPushesRewritten == 0,
          "ret of unresolved binary stack address keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          "ret of unresolved binary stack address keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "binary escape ret module verifies after the pass");
  }

  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-binary-resolved-epilogue", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee = buildCalleeWithStackBytes(
        module, rsp, "binary_resolved_epilogue", 8);
    {
      llvm::IRBuilder<> builder(entryTerminator(callee));
      llvm::Type *i64 = builder.getInt64Ty();
      auto *pointerType = llvm::PointerType::get(context, 0);
      llvm::Value *sp = builder.CreateLoad(i64, rsp);
      llvm::Value *stackArgAddr =
          builder.CreateAdd(sp, builder.getInt64(8));
      llvm::Value *epilogue =
          builder.CreateSub(stackArgAddr, builder.getInt64(8));
      llvm::Value *localSlot = builder.CreateIntToPtr(
          builder.CreateAdd(sp, builder.getInt64(-64)), pointerType);
      builder.CreateStore(epilogue, localSlot);
    }
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "binary_resolved_epilogue_caller",
        "binary_resolved_epilogue");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "resolved binary epilogue module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedEscapedCallee == 0 &&
              summary.SkippedIncompleteStackInputs == 0,
          "sub(add(sp,8),8) resolving to EntrySP+0 is not rejected");
    check(summary.PadPushesRewritten == 1,
          "resolved binary epilogue callee still allows pad rewrite");
    check(countLoadsOf(*caller, r9) == 0,
          "resolved binary epilogue dead pad-register read removed");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "resolved binary epilogue module verifies after the pass");
  }
}

// B4 残余（1）回归：动态 @RSP 污点值在 Store / Call / Return / Atomic
// 消费处必须标 Incomplete，不能把未解析栈派生值当成可安全忽略的值。
void testCalleeDynamicStackPointerTaintConsumersMarkIncomplete() {
  const auto runCase = [](llvm::StringRef name, auto &&buildCallee) {
    const std::string caseName = name.str();
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-dynamic-taint-" + caseName, context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    (void)buildCallee(module, rsp, rdi, caseName);
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, caseName + "_caller", caseName);
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " dynamic taint module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedIncompleteStackInputs >= 1,
          caseName + " dynamic @RSP taint consumer marks callee incomplete");
    check(summary.PadPushesRewritten == 0,
          caseName + " dynamic @RSP taint consumer keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          caseName + " dynamic @RSP taint consumer keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          caseName + " dynamic taint module verifies after the pass");
  };

  runCase("taint_store_local",
          [](llvm::Module &module, llvm::GlobalVariable *rsp,
             llvm::GlobalVariable *rdi,
             llvm::StringRef name) -> llvm::Function * {
            llvm::Function *callee =
                buildCalleeWithStackBytes(module, rsp, name, 8);
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            auto *pointerType =
                llvm::PointerType::get(module.getContext(), 0);
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *dyn = builder.CreateLoad(i64, rdi);
            llvm::Value *dynamicSp = builder.CreateSub(sp, dyn);
            llvm::Value *localSlot = builder.CreateIntToPtr(
                builder.CreateAdd(sp, builder.getInt64(-64)), pointerType);
            builder.CreateStore(dynamicSp, localSlot);
            return callee;
          });

  runCase("taint_call_arg",
          [](llvm::Module &module, llvm::GlobalVariable *rsp,
             llvm::GlobalVariable *rdi,
             llvm::StringRef name) -> llvm::Function * {
            llvm::Function *callee =
                buildCalleeWithStackBytes(module, rsp, name, 8);
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *dyn = builder.CreateLoad(i64, rdi);
            llvm::Value *dynamicSp = builder.CreateSub(sp, dyn);
            llvm::Function *helper = llvm::Function::Create(
                llvm::FunctionType::get(
                    llvm::Type::getVoidTy(module.getContext()), {i64}, false),
                llvm::GlobalValue::ExternalLinkage, "dynamic_taint_helper",
                module);
            builder.CreateCall(helper, {dynamicSp});
            return callee;
          });

  runCase("taint_return",
          [](llvm::Module &module, llvm::GlobalVariable *rsp,
             llvm::GlobalVariable *rdi,
             llvm::StringRef name) -> llvm::Function * {
            llvm::LLVMContext &context = module.getContext();
            llvm::Type *i64 = llvm::Type::getInt64Ty(context);
            llvm::Function *callee = llvm::Function::Create(
                llvm::FunctionType::get(i64, false),
                llvm::GlobalValue::InternalLinkage, name, module);
            llvm::BasicBlock *entry =
                llvm::BasicBlock::Create(context, "entry", callee);
            llvm::IRBuilder<> builder(entry);
            auto *pointerType = llvm::PointerType::get(context, 0);
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *stackArgAddr =
                builder.CreateAdd(sp, builder.getInt64(8));
            (void)builder.CreateLoad(
                i64, builder.CreateIntToPtr(stackArgAddr, pointerType));
            llvm::Value *dyn = builder.CreateLoad(i64, rdi);
            llvm::Value *dynamicSp = builder.CreateSub(sp, dyn);
            builder.CreateRet(dynamicSp);
            return callee;
          });

  runCase("taint_atomic_rmw",
          [](llvm::Module &module, llvm::GlobalVariable *rsp,
             llvm::GlobalVariable *rdi,
             llvm::StringRef name) -> llvm::Function * {
            llvm::Function *callee =
                buildCalleeWithStackBytes(module, rsp, name, 8);
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            auto *atomicSlot = new llvm::GlobalVariable(
                module, i64, false, llvm::GlobalValue::ExternalLinkage,
                nullptr, "dynamic_taint_atomic_rmw_slot");
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *dyn = builder.CreateLoad(i64, rdi);
            llvm::Value *dynamicSp = builder.CreateSub(sp, dyn);
            builder.CreateAtomicRMW(
                llvm::AtomicRMWInst::Add, atomicSlot, dynamicSp,
                llvm::MaybeAlign(8),
                llvm::AtomicOrdering::SequentiallyConsistent);
            return callee;
          });

  runCase("taint_atomic_cmpxchg",
          [](llvm::Module &module, llvm::GlobalVariable *rsp,
             llvm::GlobalVariable *rdi,
             llvm::StringRef name) -> llvm::Function * {
            llvm::Function *callee =
                buildCalleeWithStackBytes(module, rsp, name, 8);
            llvm::IRBuilder<> builder(entryTerminator(callee));
            llvm::Type *i64 = builder.getInt64Ty();
            auto *atomicSlot = new llvm::GlobalVariable(
                module, i64, false, llvm::GlobalValue::ExternalLinkage,
                nullptr, "dynamic_taint_atomic_cmpxchg_slot");
            llvm::Value *sp = builder.CreateLoad(i64, rsp);
            llvm::Value *dyn = builder.CreateLoad(i64, rdi);
            llvm::Value *dynamicSp = builder.CreateSub(sp, dyn);
            builder.CreateAtomicCmpXchg(
                atomicSlot, dynamicSp, builder.getInt64(0),
                llvm::MaybeAlign(8),
                llvm::AtomicOrdering::SequentiallyConsistent,
                llvm::AtomicOrdering::SequentiallyConsistent);
            return callee;
          });
}

// B4 残余（2）回归：@RBP 不再豁免“允许写入的栈指针寄存器”。
// a) 动态 @RSP 污点写入 @RBP 再经 @RBP 访存，必须标 Incomplete。
// b) 栈实参地址 EntrySP+8 写入 @RBP，即使随后 load @RBP 被 phase 0
//    折叠，也必须因 store @RBP 标 Escaped。
void testCalleeRbpStoreStackEscapeAndDynamicTaint() {
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-rbp-dynamic-store", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
    attachAbi(module);
    llvm::Function *callee =
        buildCalleeWithStackBytes(module, rsp, "rbp_dynamic_store", 8);
    {
      llvm::IRBuilder<> builder(entryTerminator(callee));
      llvm::Type *i64 = builder.getInt64Ty();
      auto *pointerType = llvm::PointerType::get(context, 0);
      llvm::Value *sp = builder.CreateLoad(i64, rsp);
      llvm::Value *dyn = builder.CreateLoad(i64, rdi);
      llvm::Value *dynamicSp = builder.CreateSub(sp, dyn);
      builder.CreateStore(dynamicSp, rbp);
      llvm::Value *rbpValue = builder.CreateLoad(i64, rbp);
      llvm::Value *addr = builder.CreateAdd(rbpValue, builder.getInt64(16));
      (void)builder.CreateLoad(
          i64, builder.CreateIntToPtr(addr, pointerType));
    }
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "rbp_dynamic_store_caller", "rbp_dynamic_store");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "rbp dynamic store module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedIncompleteStackInputs >= 1,
          "dynamic @RSP stored to @RBP marks callee incomplete");
    check(summary.PadPushesRewritten == 0,
          "dynamic @RSP stored to @RBP keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          "dynamic @RSP stored to @RBP keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "rbp dynamic store module verifies after the pass");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-rbp-static-store", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
    (void)createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
    attachAbi(module);
    llvm::Function *callee =
        buildCalleeWithStackBytes(module, rsp, "rbp_static_store", 8);
    {
      llvm::IRBuilder<> builder(entryTerminator(callee));
      llvm::Type *i64 = builder.getInt64Ty();
      llvm::Value *sp = builder.CreateLoad(i64, rsp);
      llvm::Value *stackArgAddr =
          builder.CreateAdd(sp, builder.getInt64(8));
      builder.CreateStore(stackArgAddr, rbp);
      (void)builder.CreateLoad(i64, rbp);
    }
    llvm::Function *caller = buildLivePadPushCaller(
        module, rsp, r9, "rbp_static_store_caller", "rbp_static_store");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "rbp static store module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.SkippedEscapedCallee >= 1,
          "EntrySP+8 stored to @RBP marks callee escaped");
    check(summary.PadPushesRewritten == 0,
          "EntrySP+8 stored to @RBP keeps real stack arg push");
    check(countLoadsOf(*caller, r9) == 1,
          "EntrySP+8 stored to @RBP keeps live pad-register read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "rbp static store module verifies after the pass");
  }
}

notdec::bin2llvm::NativeCallsiteHint avLogCalleeSavedReclaimHint() {
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "av_log_callee_saved_reclaim";
  hint.Callee = "av_log";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.StackArgBytes = 8;
  return hint;
}

// push %padReg; push %rbp; call @av_log; pop %r11; pop %rbx 后分支到
// 本地全宽覆写 @RBX + ret 的 epilogue 与 call @failCallee; br ret 的失败块。
// 模拟 ffmpeg-libavformat::FUN_100090 的 callee-saved pop 回收形态。
llvm::Function *buildAvLogCalleeSavedPopBranchCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *padReg, llvm::GlobalVariable *rbp,
    llvm::GlobalVariable *r11, llvm::GlobalVariable *rbx,
    llvm::StringRef failCallee) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "av_log_callee_saved_reclaim",
      module);
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  llvm::Function *failFn = declareExternalVoid(module, failCallee);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *epilogue =
      llvm::BasicBlock::Create(context, "epilogue", caller);
  llvm::BasicBlock *fail = llvm::BasicBlock::Create(context, "fail", caller);
  llvm::BasicBlock *retBlock =
      llvm::BasicBlock::Create(context, "ret_bb", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, padReg);
  pushRegister(builder, rsp, rbp);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateCondBr(builder.getInt1(false), epilogue, fail);

  builder.SetInsertPoint(epilogue);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();

  builder.SetInsertPoint(fail);
  builder.CreateCall(failFn);
  builder.CreateBr(retBlock);

  builder.SetInsertPoint(retBlock);
  builder.CreateRetVoid();
  return caller;
}

void checkAvLogTerminatingNoreturnReclaimElided(llvm::StringRef failCallee,
                                                const std::string &label) {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-terminal", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *caller = buildAvLogCalleeSavedPopBranchCaller(
      module, rsp, r10, rbp, r11, rbx, failCallee);

  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  options.CallsiteHints = {avLogCalleeSavedReclaimHint()};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        label + ": callee-saved pop dead on local overwrite or noreturn");
  check(countLoadsOf(*caller, r10) == 0,
        label + ": pad push %r10 register read removed");
  check(countLoadsOf(*caller, rbp) == 1,
        label + ": real stack arg push %rbp kept");
  check(countStoresTo(*caller, rbx) == 1,
        label + ": pop %rbx store removed, local overwrite kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        label + ": @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies after the pass");
}

void checkAvLogCrossFrameNoreturnReclaimKept(llvm::StringRef failCallee,
                                             const std::string &label) {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-cross-frame", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *caller = buildAvLogCalleeSavedPopBranchCaller(
      module, rsp, r10, rbp, r11, rbx, failCallee);

  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  options.CallsiteHints = {avLogCalleeSavedReclaimHint()};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        label + ": cross-frame noreturn call is not a dead callee-saved pop");
  check(countLoadsOf(*caller, r10) == 1,
        label + ": pad push %r10 register read kept");
  check(countLoadsOf(*caller, rbp) == 1,
        label + ": real stack arg push %rbp kept");
  check(countStoresTo(*caller, rbx) == 2,
        label + ": pop %rbx store and local overwrite both kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        label + ": module verifies after the pass");
}

// 正例 1：__stack_chk_fail 是进程终止类 noreturn，pop %rbx 前向路径均
// 本地覆写 @RBX 或终止于该调用，补位 push %r10 与 pop %rbx 一并消除。
void testCalleeSavedPopDeadViaStackChkFailElided() {
  checkAvLogTerminatingNoreturnReclaimElided(
      "__stack_chk_fail", "callee-saved pop dead via __stack_chk_fail");
}

// 正例 2：abort 同样是进程终止类 noreturn，消除行为与 __stack_chk_fail 一致。
void testCalleeSavedPopDeadViaAbortElided() {
  checkAvLogTerminatingNoreturnReclaimElided(
      "abort", "callee-saved pop dead via abort");
}

// 正例 3：_exit 是立即退出且不运行用户回调的进程中止函数。
void testCalleeSavedPopDeadViaUnderscoreExitElided() {
  checkAvLogTerminatingNoreturnReclaimElided(
      "_exit", "callee-saved pop dead via _exit");
}

// 正例 4：__assert_fail 是不可恢复中止函数。
void testCalleeSavedPopDeadViaAssertFailElided() {
  checkAvLogTerminatingNoreturnReclaimElided(
      "__assert_fail", "callee-saved pop dead via __assert_fail");
}

llvm::Function *buildHintedIndirectCalleeSavedPopCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *padReg, llvm::GlobalVariable *rbp,
    llvm::GlobalVariable *r11, llvm::GlobalVariable *rbx) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage,
      "indirect_callee_saved_reclaim", module);
  llvm::Function *failFn = declareExternalVoid(module, "__stack_chk_fail");
  llvm::PointerType *fnPtrType = llvm::PointerType::get(context, 0);
  auto *fpGlobal = new llvm::GlobalVariable(
      module, fnPtrType, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantPointerNull::get(fnPtrType), "indirect_fn");
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *epilogue =
      llvm::BasicBlock::Create(context, "epilogue", caller);
  llvm::BasicBlock *fail = llvm::BasicBlock::Create(context, "fail", caller);
  llvm::BasicBlock *retBlock =
      llvm::BasicBlock::Create(context, "ret_bb", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, padReg);
  pushRegister(builder, rsp, rbp);
  llvm::Value *fp = builder.CreateLoad(fnPtrType, fpGlobal);
  builder.CreateCall(type, fp);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateCondBr(builder.getInt1(false), epilogue, fail);

  builder.SetInsertPoint(epilogue);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();

  builder.SetInsertPoint(fail);
  builder.CreateCall(failFn);
  builder.CreateBr(retBlock);

  builder.SetInsertPoint(retBlock);
  builder.CreateRetVoid();
  return caller;
}

// 正例：`indirect: true, stack_arg_bytes: 8` 钉死间接调用的 outgoing 栈实参
// 量，覆盖 hintedCallsiteStackBytes 分支：push %r10 补位与 pop %r11/%rbx
// 回收成对消除。
void testHintedIndirectCalleeSavedPopElided() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-hinted-indirect-callee-saved", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *caller = buildHintedIndirectCalleeSavedPopCaller(
      module, rsp, r10, rbp, r11, rbx);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "hinted-indirect module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "indirect_callee_saved_reclaim";
  hint.Indirect = true;
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.StackArgBytes = 8;
  options.CallsiteHints = {hint};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "hinted indirect callee-saved reclaim elides pad push");
  check(countLoadsOf(*caller, r10) == 0,
        "hinted-indirect pad push %r10 register read removed");
  check(countLoadsOf(*caller, rbp) == 1,
        "hinted-indirect real stack arg push %rbp kept");
  check(countStoresTo(*caller, rbx) == 1,
        "hinted-indirect pop %rbx store removed, local overwrite kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "hinted-indirect @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "hinted-indirect module verifies after the pass");
}

// 负例 1：_Unwind_Resume / longjmp 会栈展开或跨帧跳转，不读 callee-saved
// 也不代表该路径终结，严禁消除 push %r10 与 pop %rbx。
void testCalleeSavedPopCrossFrameNoreturnKept() {
  checkAvLogCrossFrameNoreturnReclaimKept(
      "_Unwind_Resume", "callee-saved pop kept before _Unwind_Resume");
  checkAvLogCrossFrameNoreturnReclaimKept(
      "longjmp", "callee-saved pop kept before longjmp");
  checkAvLogCrossFrameNoreturnReclaimKept(
      "exit", "callee-saved pop kept before exit");
}

// 负例（M3）：caller-saved 同槽 `push %r10` / `pop %r10` 被 badOffsets 拒绝
// 后，pop load 必须记入 RejectedReclaimLoads，严禁从 isDeadPadReclaim 以
// “caller-saved 到 ret 即死”回退放行而删掉 push %r10 留 pop %r10。
void testCallerSavedBadOffsetsRejectedPopNotReclaimed() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-caller-saved-bad-offsets", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "av_log_same_reg_reclaim",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, r10);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "caller-saved badOffsets module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "av_log_same_reg_reclaim";
  hint.Callee = "av_log";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.StackArgBytes = 8;
  options.CallsiteHints = {hint};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "badOffsets rejected pop %r10 blocks pad push rewrite");
  check(countLoadsOf(*caller, r10) == 1,
        "caller-saved same-slot push %r10 register read kept");
  check(countStoresTo(*caller, r10) == 1,
        "caller-saved same-slot pop %r10 store kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "caller-saved badOffsets module verifies after the pass");
}

// 负例（M2）：@error 的 status 只认低 32 位；高 32 位非零、低 32 位为 0
// 时 status == 0，@error 会正常返回，不得判为 noreturn。
void testFp80DoublePushPreservedBeforeHighBitsOnlyErrorStatus() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-fp80-error-high-bits", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  (void)declareExternalVoid(module, "error");
  llvm::Function *caller = buildFp80DoublePushBeforeError(
      module, rsp, rdi, /*status=*/0x100000000ULL);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-error-high-bits module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "error with zero low 32-bit status is not noreturn");
  check(countLoadsOf(*caller, rdi) == 2,
        "fp80 double push reads kept before high-bits-only error status");
  check(countI80Stores(*caller) == 1,
        "fp80 i80 store kept before high-bits-only error status");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "fp80-error-high-bits module verifies after the pass");
}

llvm::Function *buildFp80DoublePushBeforePartialWriteError(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rdi, uint32_t writeWidth, uint64_t status) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "fp80_error_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  pushRegister(builder, rsp, rdi);
  pushRegister(builder, rsp, rdi);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  auto *i80 = llvm::IntegerType::get(context, 80);
  builder.CreateStore(llvm::ConstantInt::get(i80, 1),
                      builder.CreateIntToPtr(sp, pointerType));
  llvm::Type *statusType = llvm::IntegerType::get(context, writeWidth);
  llvm::Function *partial =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, pointerType, statusType, 64, writeWidth);
  builder.CreateCall(
      partial,
      {rdi, llvm::ConstantInt::get(statusType, status),
       builder.getInt64(0)});
  builder.CreateCall(module.getFunction("error"));
  builder.CreateRetVoid();
  return caller;
}

// 负例（M2）：@RDI 的 partial_write 只有 BitOffset==0 且 WriteWidth>=32、
// 低 32 位非零才能证明 `int status != 0`；仅写低 16 位非零不得判 noreturn，
// 写低 32 位非零仍按 noreturn 消除。
void testFp80DoublePushPartialWriteErrorStatus() {
  for (const auto &testCase :
       {std::tuple<uint32_t, bool, const char *>{16, false,
                                                 "partial write low16 nonzero"},
        std::tuple<uint32_t, bool, const char *>{32, true,
                                                 "partial write low32 nonzero"}}) {
    const uint32_t width = std::get<0>(testCase);
    const bool expectElided = std::get<1>(testCase);
    const std::string label = std::get<2>(testCase);
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-fp80-error-partial-write", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    (void)declareExternalVoid(module, "error");
    llvm::Function *caller =
        buildFp80DoublePushBeforePartialWriteError(module, rsp, rdi, width, 1);

    check(!llvm::verifyModule(module, &llvm::errs()),
          label + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

    check(summary.ClobberedPadPushesRewritten == (expectElided ? 2 : 0),
          label + ": partial_write error noreturn classification");
    check(countLoadsOf(*caller, rdi) == (expectElided ? 0 : 2),
          label + ": fp80 double push register reads");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label + ": module verifies after the pass");
  }
}

// 负例 2：pop %rbx 后无本地覆写直接 ret，ret 不能作为 callee-saved 死值依据。
void testCalleeSavedPopDirectRetKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-direct-ret", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "av_log_callee_saved_reclaim",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushRegister(builder, rsp, rbp);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "direct-ret callee-saved module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  options.CallsiteHints = {avLogCalleeSavedReclaimHint()};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "direct ret does not kill a callee-saved pop");
  check(countLoadsOf(*caller, r10) == 1,
        "direct-ret pad push %r10 register read kept");
  check(countStoresTo(*caller, rbx) == 1,
        "direct-ret pop %rbx store kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "direct-ret callee-saved module verifies after the pass");
}

// 负例 3：pop %rbx 后在本地全宽覆写前先读取 @RBX，必须保守保留。
void testCalleeSavedPopReadBeforeOverwriteKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-read-first", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "av_log_callee_saved_reclaim",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushRegister(builder, rsp, rbp);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  llvm::Value *live = builder.CreateLoad(builder.getInt64Ty(), rbx);
  builder.CreateStore(live, rdi);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "read-before-overwrite module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  options.CallsiteHints = {avLogCalleeSavedReclaimHint()};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "read of @RBX before local overwrite keeps the callee-saved pop");
  check(countLoadsOf(*caller, rbx) == 1,
        "read of @RBX after pop kept");
  check(countStoresTo(*caller, rbx) == 2,
        "pop %rbx store and local overwrite both kept");
  check(countLoadsOf(*caller, r10) == 1,
        "read-before-overwrite pad push %r10 register read kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "read-before-overwrite module verifies after the pass");
}

// 负例 4：push %rbx 与 pop %rbx 同槽，badOffsets 护栏必须阻止成对消除。
void testCalleeSavedSameRegPushPopKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-same-reg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *caller = buildAvLogCalleeSavedPopBranchCaller(
      module, rsp, rbx, rbp, r11, rbx, "__stack_chk_fail");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "same-reg callee-saved module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  options.CallsiteHints = {avLogCalleeSavedReclaimHint()};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "same-register push %rbx / pop %rbx is blocked by badOffsets");
  check(countLoadsOf(*caller, rbx) == 1,
        "same-register push %rbx register read kept");
  check(countStoresTo(*caller, rbx) == 2,
        "same-register pop %rbx store and local overwrite both kept");
  check(countLoadsOf(*caller, rbp) == 1,
        "same-register real stack arg push %rbp kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "same-reg callee-saved module verifies after the pass");
}

// 负例（m1）：非入口块中的 `push %rbx; ...; pop %rbx` 不在
// PrologueSaveSlots 中（入口块先有 call 隔离），隔离验证 badOffsets 路径。
void testNonEntryCalleeSavedSameRegPushPopKeptByBadOffsets() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-nonentry-callee-saved", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *isolator = declareExternalVoid(module, "isolator");
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  llvm::Function *failFn = declareExternalVoid(module, "__stack_chk_fail");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage,
      "nonentry_callee_saved_reclaim", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *work = llvm::BasicBlock::Create(context, "work", caller);
  llvm::BasicBlock *epilogue =
      llvm::BasicBlock::Create(context, "epilogue", caller);
  llvm::BasicBlock *fail = llvm::BasicBlock::Create(context, "fail", caller);
  llvm::BasicBlock *retBlock =
      llvm::BasicBlock::Create(context, "ret_bb", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(isolator);
  builder.CreateBr(work);

  builder.SetInsertPoint(work);
  pushRegister(builder, rsp, rbx);
  pushRegister(builder, rsp, rbp);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateCondBr(builder.getInt1(false), epilogue, fail);

  builder.SetInsertPoint(epilogue);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();

  builder.SetInsertPoint(fail);
  builder.CreateCall(failFn);
  builder.CreateBr(retBlock);

  builder.SetInsertPoint(retBlock);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "non-entry badOffsets module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "nonentry_callee_saved_reclaim";
  hint.Callee = "av_log";
  hint.Block = "work";
  hint.Occurrence = 0;
  hint.StackArgBytes = 8;
  options.CallsiteHints = {hint};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "non-entry same-register push/pop blocked by badOffsets");
  check(countLoadsOf(*caller, rbx) == 1,
        "non-entry push %rbx register read kept");
  check(countStoresTo(*caller, rbx) == 2,
        "non-entry pop %rbx store and local overwrite both kept");
  check(countLoadsOf(*caller, rbp) == 1,
        "non-entry real stack arg push %rbp kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "non-entry badOffsets module verifies after the pass");
}

// 负例（m1）：pop %rbx 后一臂本地全宽覆写 @RBX 再 ret，另一臂直达 ret；
// callee-saved 的直达 ret 路径不是死值依据，必须保守保留。
void testCalleeSavedPopMixedOverwriteAndDirectRetKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-callee-saved-mixed-ret", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "av_log_callee_saved_reclaim",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *epilogue =
      llvm::BasicBlock::Create(context, "epilogue", caller);
  llvm::BasicBlock *directRet =
      llvm::BasicBlock::Create(context, "direct_ret", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushRegister(builder, rsp, rbp);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateCondBr(builder.getInt1(false), epilogue, directRet);

  builder.SetInsertPoint(epilogue);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();

  builder.SetInsertPoint(directRet);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "mixed-ret module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  options.CallsiteHints = {avLogCalleeSavedReclaimHint()};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "direct-ret arm keeps the callee-saved pop");
  check(countLoadsOf(*caller, r10) == 1,
        "mixed-ret pad push %r10 register read kept");
  check(countStoresTo(*caller, rbx) == 2,
        "mixed-ret pop %rbx store and local overwrite both kept");
  check(countLoadsOf(*caller, rbp) == 1,
        "mixed-ret real stack arg push %rbp kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "mixed-ret module verifies after the pass");
}

// 负例（m2）：内部 callee 已证 ExactUpperBound 时，冲突的调用点 hint
// 不得静默覆盖静态精确 D：静态 D=8 与 24B outgoing 布局不匹配必须拒绝。
void testExactUpperBoundInternalCalleeIgnoresConflictingHint() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-exact-callee-hint-conflict", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  attachAbi(module);
  buildCallee(module, rsp);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage,
      "exact_callee_hint_conflict", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  pushConstant(builder, rsp, 0);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(module.getFunction("callee"));
  addStackPointer(builder, rsp, 32);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "exact-callee hint-conflict module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "exact_callee_hint_conflict";
  hint.Callee = "callee";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.StackArgBytes = 24;
  options.CallsiteHints = {hint};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "conflicting hint does not override ExactUpperBound static D");
  check(countLoadsOf(*caller, r10) == 1,
        "exact-callee conflict keeps pad push %r10 register read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "exact-callee hint-conflict module verifies after the pass");
}

// 正例：>270 块的大 CFG 中部有一条同槽未验证 load，补位 push %r10
// 位于独立错误出口分支（2-3 块即到达 ret / __stack_chk_fail），与中部
// load 无前向路径。反向搜索从 load 回溯会超过 256 块预算，前向搜索只需
// 扫描错误出口分支即可严格证明不可达，从而消除 push %r10 与 pop %rbx。
void testLargeCfgExitPadEliminatedByForwardSearch() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-large-cfg-forward-exit", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  llvm::Function *stackChkFail =
      declareExternalVoid(module, "__stack_chk_fail");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0),
      "large_cfg_load_sink");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage,
      "large_cfg_forward_exit_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *errorEntry =
      llvm::BasicBlock::Create(context, "error_entry", caller);
  llvm::BasicBlock *errorEpilogue =
      llvm::BasicBlock::Create(context, "error_epilogue", caller);
  llvm::BasicBlock *errorFail =
      llvm::BasicBlock::Create(context, "error_fail", caller);
  llvm::BasicBlock *errorRet =
      llvm::BasicBlock::Create(context, "error_ret", caller);
  llvm::BasicBlock *mainFirst =
      llvm::BasicBlock::Create(context, "main_0", caller);
  llvm::BasicBlock *mainRet =
      llvm::BasicBlock::Create(context, "main_ret", caller);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCondBr(builder.getInt1(false), errorEntry, mainFirst);

  builder.SetInsertPoint(errorEntry);
  pushRegister(builder, rsp, r10);
  pushRegister(builder, rsp, rbp);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateCondBr(builder.getInt1(false), errorEpilogue, errorFail);

  builder.SetInsertPoint(errorEpilogue);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();

  builder.SetInsertPoint(errorFail);
  builder.CreateCall(stackChkFail);
  builder.CreateBr(errorRet);

  builder.SetInsertPoint(errorRet);
  builder.CreateRetVoid();

  constexpr unsigned MainBlocks = 560;
  constexpr unsigned MidBlock = MainBlocks / 2;
  llvm::BasicBlock *current = mainFirst;
  for (unsigned index = 0; index < MainBlocks; ++index) {
    builder.SetInsertPoint(current);
    if (index == MidBlock) {
      llvm::Value *sp = builder.CreateLoad(builder.getInt64Ty(), rsp);
      llvm::Value *slot = builder.CreateAdd(sp, builder.getInt64(-8));
      llvm::Value *pointer =
          builder.CreateIntToPtr(slot, llvm::PointerType::get(context, 0));
      llvm::Value *loaded =
          builder.CreateLoad(builder.getInt64Ty(), pointer);
      builder.CreateStore(loaded, sink);
    }
    llvm::BasicBlock *next =
        index + 1 == MainBlocks
            ? mainRet
            : llvm::BasicBlock::Create(
                  context, "main_" + std::to_string(index + 1), caller);
    builder.CreateBr(next);
    current = next;
  }
  builder.SetInsertPoint(mainRet);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "large-cfg forward-exit module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "large_cfg_forward_exit_caller";
  hint.Callee = "av_log";
  hint.Block = "error_entry";
  hint.Occurrence = 0;
  hint.StackArgBytes = 8;
  options.CallsiteHints = {hint};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "forward search proves mid-CFG load unreachable from error exit pad");
  check(countLoadsOf(*caller, r10) == 0,
        "large-cfg pad push %r10 register read removed");
  check(countLoadsOf(*caller, rbp) == 1,
        "large-cfg real stack arg push %rbp kept");
  check(countStoresTo(*caller, rbx) == 1,
        "large-cfg pop %rbx store removed, local overwrite kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "large-cfg forward-exit module verifies after the pass");
}

// 负例：循环块首有同槽未验证 load，块尾补位 push %r10 后经调用/回收
// 回跳块首，中间无同槽完整覆写。前向搜索回到块首必须命中该 load 并
// 保守保留 padStore，绝不能因把初始块预先标 visited 而漏掉回边误删。
void testLoopBackedgeSameSlotLoadKeepsPad() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-loop-backedge-same-slot-load", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *avLog = declareExternalVoid(module, "av_log");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0),
      "loop_backedge_load_sink");
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage,
      "loop_backedge_same_slot_pad", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", caller);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateBr(loop);

  builder.SetInsertPoint(loop);
  llvm::Value *sp = builder.CreateLoad(builder.getInt64Ty(), rsp);
  llvm::Value *slot = builder.CreateAdd(sp, builder.getInt64(-8));
  llvm::Value *pointer =
      builder.CreateIntToPtr(slot, llvm::PointerType::get(context, 0));
  llvm::Value *loaded = builder.CreateLoad(builder.getInt64Ty(), pointer);
  builder.CreateStore(loaded, sink);
  pushRegister(builder, rsp, r10);
  pushRegister(builder, rsp, rbp);
  builder.CreateCall(avLog);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateCondBr(builder.getInt1(false), loop, exit);

  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "loop-backedge same-slot-load module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "loop_backedge_same_slot_pad";
  hint.Callee = "av_log";
  hint.Block = "loop";
  hint.Occurrence = 0;
  hint.StackArgBytes = 8;
  options.CallsiteHints = {hint};
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "forward search follows loop backedge to block-head same-slot load");
  check(countLoadsOf(*caller, r10) == 1,
        "loop-backedge pad push %r10 register read kept conservatively");
  check(countLoadsOf(*caller, rbp) == 1,
        "loop-backedge real stack arg push %rbp kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "loop-backedge same-slot-load module verifies after the pass");
}

// ---------------------------------------------------------------------------
// 跨二次 0 栈参调用延迟回收 + NoReadBeforeOverwrite 跨函数摘要
// ---------------------------------------------------------------------------

llvm::Function *buildDynamicIncompleteCallee(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rdi, llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *index = builder.CreateLoad(i64, rdi);
  llvm::Value *scaled = builder.CreateShl(index, builder.getInt64(3));
  llvm::Value *address =
      builder.CreateAdd(builder.CreateAdd(sp, builder.getInt64(8)), scaled);
  (void)builder.CreateLoad(i64, builder.CreateIntToPtr(address, pointerType));
  builder.CreateRetVoid();
  return callee;
}

// 动态 SP（no-sp）+ 补位 push %r10 + 真栈参 push $0 +
// calleeD8 (D=8) → secondCallee → pop %r11; pop %rbx; 本地全宽覆写 %rbx。
llvm::Function *buildDeferredReclaimCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rax, llvm::GlobalVariable *r10,
    llvm::GlobalVariable *r11, llvm::GlobalVariable *rbx,
    llvm::Function *calleeD8, llvm::Function *secondCallee,
    llvm::StringRef name,
    std::optional<int64_t> readSlotOffsetBetweenCalls = std::nullopt,
    bool branchWithoutOverwrite = false) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);

  subtractDynamicStackPointer(builder, rsp, rax);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(calleeD8);
  if (readSlotOffsetBetweenCalls) {
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *address = builder.CreateAdd(
        sp, builder.getInt64(*readSlotOffsetBetweenCalls));
    llvm::Value *loaded =
        builder.CreateLoad(i64, builder.CreateIntToPtr(address, pointerType));
    auto *sink = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantInt::get(i64, 0), name + "_slot_sink");
    builder.CreateStore(loaded, sink);
  }
  builder.CreateCall(secondCallee);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  if (branchWithoutOverwrite) {
    llvm::BasicBlock *overwrite =
        llvm::BasicBlock::Create(context, "overwrite", caller);
    llvm::BasicBlock *retBlock =
        llvm::BasicBlock::Create(context, "ret_bb", caller);
    builder.CreateCondBr(builder.getInt1(false), overwrite, retBlock);
    builder.SetInsertPoint(overwrite);
    builder.CreateStore(builder.getInt64(1), rbx);
    builder.CreateRetVoid();
    builder.SetInsertPoint(retBlock);
    builder.CreateRetVoid();
  } else {
    builder.CreateStore(builder.getInt64(1), rbx);
    builder.CreateRetVoid();
  }
  return caller;
}

// 正例 1：内部 D=8 调用 → 内部 D=0 调用 → pop %r11; pop %rbx（本地覆写），
// 动态 SP 无 hint，补位 push %r10 与两条回收 pop 应成对消除。
void testClobberedPadDeferredReclaimAcrossZeroArgCall() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-deferred-reclaim", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *calleeD8 =
      buildCalleeWithStackBytes(module, rsp, "deferred_callee_d8", 8);
  llvm::Function *calleeD0 =
      buildCalleeWithStackBytes(module, rsp, "deferred_callee_d0", 0);
  llvm::Function *caller = buildDeferredReclaimCaller(
      module, rsp, rax, r10, r11, rbx, calleeD8, calleeD0,
      "deferred_reclaim_caller");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred-reclaim module verifies before the pass");
  size_t rspStoresBefore = countStoresTo(*caller, rsp);
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesFound == 1,
        "deferred reclaim finds one clobbered pad push without hint");
  check(summary.ClobberedPadPushesRewritten == 1,
        "deferred reclaim rewrites pad push across zero-arg internal call");
  check(countLoadsOf(*caller, r10) == 0,
        "deferred reclaim pad push %r10 register read removed");
  check(countStoresTo(*caller, r11) == 0,
        "deferred reclaim pop %r11 register write removed");
  check(countStoresTo(*caller, rbx) == 1,
        "deferred reclaim pop %rbx removed while local overwrite kept");
  check(countStoresTo(*caller, rsp) == rspStoresBefore,
        "deferred reclaim @RSP updates preserved");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred-reclaim module verifies after the pass");
}

// 正例 1b：两次调用之间读取更高 caller 帧槽 [SP+32]（不在 outgoing 回收
// 区间 [0,16) 内），readRanges 护栏不得误伤。
void testClobberedPadDeferredReclaimAllowsHigherFrameRead() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-deferred-reclaim-frame-read", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *calleeD8 =
      buildCalleeWithStackBytes(module, rsp, "frame_read_callee_d8", 8);
  llvm::Function *calleeD0 =
      buildCalleeWithStackBytes(module, rsp, "frame_read_callee_d0", 0);
  llvm::Function *caller = buildDeferredReclaimCaller(
      module, rsp, rax, r10, r11, rbx, calleeD8, calleeD0,
      "deferred_reclaim_frame_read_caller",
      /*readSlotOffsetBetweenCalls=*/int64_t{32});

  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred frame-read module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 1,
        "higher-frame [SP+32] read does not block deferred reclaim");
  check(countLoadsOf(*caller, r10) == 0,
        "higher-frame read deferred pad register read removed");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred frame-read module verifies after the pass");
}

// 负例 1：第二个调用 D>0 或 Incomplete/逃逸，保守拒绝延迟回收。
void testClobberedPadDeferredReclaimRejectsSecondCallee() {
  auto runCase = [](llvm::StringRef label, bool incompleteCallee) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-deferred-reclaim-reject",
                        context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *calleeD8 =
        buildCalleeWithStackBytes(module, rsp, "reject_callee_d8", 8);
    llvm::Function *second =
        incompleteCallee
            ? buildDynamicIncompleteCallee(module, rsp, rdi,
                                           "reject_callee_incomplete")
            : buildCalleeWithStackBytes(module, rsp, "reject_callee_d8_two",
                                        8);
    llvm::Function *caller = buildDeferredReclaimCaller(
        module, rsp, rax, r10, r11, rbx, calleeD8, second,
        "deferred_reject_caller");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == 0,
          label.str() + ": non-zero/incomplete second call rejects reclaim");
    check(countLoadsOf(*caller, r10) == 1,
          label.str() + ": pad push %r10 register read kept");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };
  runCase("second call D=8", false);
  runCase("second call incomplete dynamic stack read", true);
}

// 负例 2：pop %rbx 后存在未本地覆写直接返回的路径，callee-saved 回收
// 必须保守拒绝。
void testClobberedPadDeferredReclaimRejectsLiveCalleeSavedPath() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-deferred-reclaim-callee-saved-live",
                      context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *calleeD8 =
      buildCalleeWithStackBytes(module, rsp, "live_callee_d8", 8);
  llvm::Function *calleeD0 =
      buildCalleeWithStackBytes(module, rsp, "live_callee_d0", 0);
  llvm::Function *caller = buildDeferredReclaimCaller(
      module, rsp, rax, r10, r11, rbx, calleeD8, calleeD0,
      "deferred_live_callee_saved_caller", std::nullopt,
      /*branchWithoutOverwrite=*/true);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred callee-saved-live module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "callee-saved pop with a non-overwritten return path rejects reclaim");
  check(countLoadsOf(*caller, r10) == 1,
        "live callee-saved path keeps pad push %r10 register read");
  check(countStoresTo(*caller, rbx) >= 1,
        "live callee-saved path keeps pop %rbx write");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred callee-saved-live module verifies after the pass");
}

// 负例 3：两次调用之间读取 outgoing 区的 [SP+8]，readRanges 护栏拒绝。
void testClobberedPadDeferredReclaimRejectsOutgoingSlotRead() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-deferred-reclaim-slot-read", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *calleeD8 =
      buildCalleeWithStackBytes(module, rsp, "slot_read_callee_d8", 8);
  llvm::Function *calleeD0 =
      buildCalleeWithStackBytes(module, rsp, "slot_read_callee_d0", 0);
  llvm::Function *caller = buildDeferredReclaimCaller(
      module, rsp, rax, r10, r11, rbx, calleeD8, calleeD0,
      "deferred_reclaim_slot_read_caller",
      /*readSlotOffsetBetweenCalls=*/int64_t{8});

  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred slot-read module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "outgoing [SP+8] read between calls rejects deferred reclaim");
  check(countLoadsOf(*caller, r10) == 1,
        "outgoing-slot-read keeps pad push %r10 register read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "deferred slot-read module verifies after the pass");
}

// 用户 --external-prototypes 提供的 0 栈参外部函数必须被 isZeroStackArgCall
// 识别（同时验证 FixedArgs<=6、GP/XMM 溢出与 LongDouble 反例）。
void testClobberedPadDeferredReclaimUserZeroArgExternalPrototype() {
  auto runCase = [](llvm::StringRef label,
                    const std::optional<
                        notdec::bin2llvm::NativeExternalPrototype> &prototype,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-deferred-user-proto", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    attachAbi(module);
    llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
    llvm::Function *sprintfChk = declareExternalVoid(module, "__sprintf_chk");
    llvm::Function *customZero = declareExternalVoid(module, "custom_zero");
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage,
        "deferred_user_proto_caller", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    subtractDynamicStackPointer(builder, rsp, rax);
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(sprintfChk);
    builder.CreateCall(customZero);
    popRegister(builder, rsp, r11);
    popRegister(builder, rsp, rbx);
    builder.CreateStore(builder.getInt64(1), rbx);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    if (prototype) {
      options.ExternalPrototypes["custom_zero"] = *prototype;
    }
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 register read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  notdec::bin2llvm::NativeExternalPrototype inRegs;
  inRegs.FixedArgs = 2;
  inRegs.TypedParams = {ValueType::PointerSized, ValueType::Double};
  runCase("user typed zero-stack-arg prototype", inRegs, true);

  notdec::bin2llvm::NativeExternalPrototype tooManyUntyped;
  tooManyUntyped.FixedArgs = 7;
  runCase("user untyped FixedArgs=7 prototype", tooManyUntyped, false);

  notdec::bin2llvm::NativeExternalPrototype untypedThree;
  untypedThree.FixedArgs = 3;
  runCase("user untyped FixedArgs=3 prototype rejected", untypedThree,
          false);

  notdec::bin2llvm::NativeExternalPrototype xmmOverflow;
  xmmOverflow.FixedArgs = 9;
  xmmOverflow.TypedParams.assign(9, ValueType::Double);
  runCase("user typed XMM overflow prototype", xmmOverflow, false);

  notdec::bin2llvm::NativeExternalPrototype longDoubleParam;
  longDoubleParam.FixedArgs = 1;
  longDoubleParam.TypedParams = {ValueType::LongDouble};
  runCase("user typed LongDouble stack param prototype", longDoubleParam,
          false);
}

enum class NoReadCalleeMode {
  MemsetClobber,
  ReadR8,
  UnknownExternal,
  IndirectCall,
};

// sp_clear_like：早退 if (!rdi) return; 另一分支调 memset（或读 @R8 /
// 未知外部 / 间接调用），从不读 @R8 的模式应得到 NoReadBeforeOverwrite。
llvm::Function *buildNoReadSummaryCallee(
    llvm::Module &module, llvm::GlobalVariable *rdi,
    llvm::GlobalVariable *r8, llvm::StringRef name,
    NoReadCalleeMode mode) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *earlyRet =
      llvm::BasicBlock::Create(context, "early_ret", function);
  llvm::BasicBlock *work = llvm::BasicBlock::Create(context, "work", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *condition = builder.CreateLoad(i64, rdi);
  builder.CreateCondBr(builder.CreateICmpEQ(condition, builder.getInt64(0)),
                       earlyRet, work);
  builder.SetInsertPoint(earlyRet);
  builder.CreateRetVoid();
  builder.SetInsertPoint(work);
  switch (mode) {
  case NoReadCalleeMode::MemsetClobber:
    builder.CreateCall(getOrDeclareExternalVoid(module, "memset"));
    break;
  case NoReadCalleeMode::ReadR8: {
    llvm::Value *loaded = builder.CreateLoad(i64, r8);
    auto *sink = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantInt::get(i64, 0), name + "_r8_sink");
    builder.CreateStore(loaded, sink);
    break;
  }
  case NoReadCalleeMode::UnknownExternal:
    builder.CreateCall(
        getOrDeclareExternalVoid(module, "unknown_side_effect"));
    break;
  case NoReadCalleeMode::IndirectCall: {
    llvm::PointerType *fnPtrType = llvm::PointerType::get(context, 0);
    auto *fpGlobal = new llvm::GlobalVariable(
        module, fnPtrType, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantPointerNull::get(fnPtrType), name + "_indirect_fp");
    llvm::Value *fp = builder.CreateLoad(fnPtrType, fpGlobal);
    builder.CreateCall(type, fp);
    break;
  }
  }
  builder.CreateRetVoid();
  return function;
}

// 回收上下文：ext_setup → push %r11(补位) + push %rax(真栈参) →
// __sprintf_chk → pop %rax + pop popReg(补位槽) → after:
// call sp_clear_like → [caller 侧读/覆写或直接 ret]。
llvm::Function *buildNoReadReclaimCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rax, llvm::GlobalVariable *r11,
    llvm::GlobalVariable *popReg, llvm::Function *callee,
    llvm::StringRef name, bool overwriteAfterCall, bool readAfterCall) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Function *extSetup = getOrDeclareExternalVoid(module, "ext_setup");
  llvm::Function *sprintfChk = getOrDeclareExternalVoid(module, "__sprintf_chk");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *after =
      llvm::BasicBlock::Create(context, "after_call", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  builder.CreateCall(extSetup);
  pushRegister(builder, rsp, r11);
  pushRegister(builder, rsp, rax);
  builder.CreateCall(sprintfChk);
  popRegister(builder, rsp, rax);
  popRegister(builder, rsp, popReg);
  builder.CreateBr(after);

  builder.SetInsertPoint(after);
  builder.CreateCall(callee);
  if (readAfterCall) {
    llvm::Value *loaded = builder.CreateLoad(i64, popReg);
    auto *sink = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantInt::get(i64, 0), name + "_after_sink");
    builder.CreateStore(loaded, sink);
  }
  if (overwriteAfterCall) {
    builder.CreateStore(builder.getInt64(1), popReg);
  }
  builder.CreateRetVoid();
  return caller;
}

// 正例 2：pop %r8 后调用 sp_clear_like（早退 + memset 分支，从不读 @R8），
// 返回后 @R8 本地覆写或直接 ret，均应判定 dead 并消除补位 push %r11。
void testNoReadBeforeOverwriteCalleeElidesPad() {
  auto runCase = [](llvm::StringRef label, bool overwriteAfterCall) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-no-read-elide", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee = buildNoReadSummaryCallee(
        module, rdi, r8, "sp_clear_like", NoReadCalleeMode::MemsetClobber);
    llvm::Function *caller = buildNoReadReclaimCaller(
        module, rsp, rax, r11, r8, callee, "no_read_elide_caller",
        overwriteAfterCall, /*readAfterCall=*/false);

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    size_t rspStoresBefore = countStoresTo(*caller, rsp);
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == 1,
          label.str() + ": NoReadBeforeOverwrite callee elides pad push");
    check(countLoadsOf(*caller, r11) == 0,
          label.str() + ": pad push %r11 register read removed");
    check(countStoresTo(*caller, r8) == (overwriteAfterCall ? 1 : 0),
          label.str() + ": pop %r8 write and overwrite counts");
    check(countStoresTo(*caller, rsp) == rspStoresBefore,
          label.str() + ": @RSP updates preserved");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };
  runCase("NoRead callee + post-call overwrite", true);
  runCase("NoRead callee + direct ret", false);
}

// 负例 4：内部 callee 在某分支读 @R8，或调未知外部/间接调用，均不满足
// NoReadBeforeOverwrite，pop %r8 保守保留、补位 push 不消除。
void testNoReadBeforeOverwriteRejectsReadOrUnknownCallee() {
  auto runCase = [](llvm::StringRef label, NoReadCalleeMode mode) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-no-read-reject-callee", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee = buildNoReadSummaryCallee(
        module, rdi, r8, "sp_clear_bad", mode);
    llvm::Function *caller = buildNoReadReclaimCaller(
        module, rsp, rax, r11, r8, callee, "no_read_reject_caller",
        /*overwriteAfterCall=*/true, /*readAfterCall=*/false);

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == 0,
          label.str() + ": bad NoRead callee rejects pad push elimination");
    check(countLoadsOf(*caller, r11) == 1,
          label.str() + ": pad push %r11 register read kept");
    check(countStoresTo(*caller, r8) >= 1,
          label.str() + ": pop %r8 write kept");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };
  runCase("callee reads R8 on branch", NoReadCalleeMode::ReadR8);
  runCase("callee calls unknown external", NoReadCalleeMode::UnknownExternal);
  runCase("callee performs indirect call", NoReadCalleeMode::IndirectCall);
}

// 负例 5：callee 满足 NoReadBeforeOverwrite(R8)，但返回后 caller 读了
// @R8；调用点必须 continue 而非 terminatedPath，仍判定 live 保守拒绝。
void testNoReadBeforeOverwriteRejectsCallerReadAfterCall() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-no-read-caller-read", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *callee = buildNoReadSummaryCallee(
      module, rdi, r8, "sp_clear_like_read_after",
      NoReadCalleeMode::MemsetClobber);
  llvm::Function *caller = buildNoReadReclaimCaller(
      module, rsp, rax, r11, r8, callee, "no_read_caller_read_caller",
      /*overwriteAfterCall=*/false, /*readAfterCall=*/true);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "no-read caller-read module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "caller read @R8 after NoRead callee keeps pad push");
  check(countLoadsOf(*caller, r11) == 1,
        "caller read @R8 keeps pad push %r11 register read");
  check(countStoresTo(*caller, r8) >= 1,
        "caller read @R8 keeps pop %r8 write");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "no-read caller-read module verifies after the pass");
}

// 负例 6：callee-saved pop %rbx（RequireLocalOverwriteOnly）即使调用了
// 不读 @RBX 的内部函数，未本地覆写仍必须保守拒绝。
void testNoReadBeforeOverwriteCalleeSavedPopStillRejected() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-no-read-callee-saved", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  llvm::Function *callee = buildNoReadSummaryCallee(
      module, rdi, r8, "sp_clear_like_callee_saved",
      NoReadCalleeMode::MemsetClobber);
  llvm::Function *caller = buildNoReadReclaimCaller(
      module, rsp, rax, r11, rbx, callee,
      "no_read_callee_saved_caller", /*overwriteAfterCall=*/false,
      /*readAfterCall=*/false);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "no-read callee-saved module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "callee-saved pop is not relaxed by NoReadBeforeOverwrite");
  check(countLoadsOf(*caller, r11) == 1,
        "callee-saved NoRead path keeps pad push %r11 register read");
  check(countStoresTo(*caller, rbx) == 1,
        "callee-saved pop %rbx write kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "no-read callee-saved module verifies after the pass");
}

// B1：用户 Options.ExternalPrototypes 覆盖内置 memset（vararg / param_slots）
// 后，NoReadBeforeOverwrite 不得再凭内置表把 callee 判成不读 @R8。
void testExternalPrototypeOverrideBlocksNoReadSummary() {
  auto runCase = [](llvm::StringRef label,
                    const notdec::bin2llvm::NativeExternalPrototype &overrideProto,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-b1-external-override", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *callee = buildNoReadSummaryCallee(
        module, rdi, r8, "memset_override_callee",
        NoReadCalleeMode::MemsetClobber);
    llvm::Function *caller = buildNoReadReclaimCaller(
        module, rsp, rax, r11, r8, callee, "memset_override_caller",
        /*overwriteAfterCall=*/false, /*readAfterCall=*/false);

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    options.ExternalPrototypes["memset"] = overrideProto;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r11) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r11 read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  notdec::bin2llvm::NativeExternalPrototype varargMemset;
  varargMemset.FixedArgs = 3;
  varargMemset.VarArg = true;
  varargMemset.TypedParams = {ValueType::PointerSized, ValueType::I8,
                              ValueType::PointerSized};
  runCase("memset override vararg=true", varargMemset, false);

  notdec::bin2llvm::NativeExternalPrototype slotMemset;
  slotMemset.FixedArgs = 3;
  slotMemset.TypedParams = {ValueType::PointerSized, ValueType::I8,
                            ValueType::PointerSized};
  slotMemset.ParamSlots.push_back({"R8", 0});
  runCase("memset override param_slots R8", slotMemset, false);

  notdec::bin2llvm::NativeExternalPrototype sysvMemset;
  sysvMemset.FixedArgs = 3;
  sysvMemset.TypedParams = {ValueType::PointerSized, ValueType::I8,
                            ValueType::PointerSized};
  sysvMemset.CallingConvention = "sysv";
  runCase("memset override sysv typed control", sysvMemset, true);
}

// B2：外部调用 R10/R11 clobber-without-reading 先过原型/ABI 校验；
// param_slots、win64 原型、win64 声明、vararg 原型都必须保守拒绝。
void testExternalClobberWithoutReadingHonorsPrototypeAbi() {
  auto runCase = [](llvm::StringRef label, bool useR11,
                    const std::optional<
                        notdec::bin2llvm::NativeExternalPrototype> &prototype,
                    bool win64Declaration, bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-b2-clobber-abi", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
    attachAbi(module);
    llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
    llvm::Function *clobberCall = declareExternalVoid(module, "free");
    llvm::Function *probe = nullptr;
    if (win64Declaration) {
      probe = declareExternalVoid(module, "strlen");
      probe->setCallingConv(llvm::CallingConv::Win64);
    } else {
      probe = declareExternalVoid(module, "custom_probe");
    }
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "b2_caller", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, r8);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(clobberCall);
    popRegister(builder, rsp, rdx);
    popRegister(builder, rsp, useR11 ? r11 : r10);
    builder.CreateCall(probe);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    if (prototype) {
      options.ExternalPrototypes["custom_probe"] = *prototype;
    }
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r8) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r8 read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  notdec::bin2llvm::NativeExternalPrototype typedSysv;
  typedSysv.FixedArgs = 1;
  typedSysv.TypedParams = {ValueType::PointerSized};
  runCase("sysv typed R10 positive control", false, typedSysv, false, true);
  runCase("sysv typed R11 positive control", true, typedSysv, false, true);

  notdec::bin2llvm::NativeExternalPrototype paramSlots = typedSysv;
  paramSlots.ParamSlots.push_back({"R8", 0});
  runCase("param_slots R10 kept", false, paramSlots, false, false);

  notdec::bin2llvm::NativeExternalPrototype win64Proto = typedSysv;
  win64Proto.CallingConvention = "win64";
  runCase("win64 prototype R11 kept", true, win64Proto, false, false);

  notdec::bin2llvm::NativeExternalPrototype varargProto = typedSysv;
  varargProto.VarArg = true;
  // SysV x86-64 ABI 下变参函数不通过 R10/R11 传参，R10/R11 仍按
  // clobber-without-reading 放行；只有 ParamSlots / 非 SysV 约定才拒绝。
  runCase("sysv vararg prototype R10 allowed", false, varargProto, false,
          true);

  runCase("win64 LLVM declaration strlen R10 kept", false, std::nullopt,
          true, false);
}

// B3：isZeroStackArgCall 对 TypedParams.empty() 的外部原型也必须拒绝
// win64/fastcall/stdcall 等非 SysV/cdecl 调用约定。
void testZeroStackArgCallRejectsNonSysVConventions() {
  auto runCase = [](llvm::StringRef label,
                    const std::string &convention, bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-b3-conventions", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    attachAbi(module);
    llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
    llvm::Function *sprintfChk =
        declareExternalVoid(module, "__sprintf_chk");
    llvm::Function *customZero =
        declareExternalVoid(module, "custom_zero");
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "b3_caller", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    subtractDynamicStackPointer(builder, rsp, rax);
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(sprintfChk);
    builder.CreateCall(customZero);
    popRegister(builder, rsp, r11);
    popRegister(builder, rsp, rbx);
    builder.CreateStore(builder.getInt64(1), rbx);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    notdec::bin2llvm::NativeExternalPrototype prototype;
    prototype.FixedArgs = 0;
    prototype.CallingConvention = convention;
    options.ExternalPrototypes["custom_zero"] = prototype;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  runCase("untyped empty-convention sysv control", "", true);
  runCase("untyped win64 rejected", "win64", false);
  runCase("untyped fastcall rejected", "fastcall", false);
  runCase("untyped stdcall rejected", "stdcall", false);
}

// B4：动态 SP 下 pop %r11; pop %rbx 回收完成后，再从 [%rsp - 8] 读旧
// outgoing 槽（补位槽）必须保守拒绝；无该读的正例仍可消除。
void testClobberedPadDynamicReclaimRejectsPostReclaimSlotRead() {
  auto runCase = [](llvm::StringRef label, bool postRead,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-b4-post-reclaim-read", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    attachAbi(module);
    llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
    llvm::Function *sprintfChk =
        declareExternalVoid(module, "__sprintf_chk");
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "b4_caller", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i64 = builder.getInt64Ty();
    auto *pointerType = llvm::PointerType::get(context, 0);
    subtractDynamicStackPointer(builder, rsp, rax);
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(sprintfChk);
    popRegister(builder, rsp, r11);
    popRegister(builder, rsp, rbx);
    if (postRead) {
      llvm::Value *sp = builder.CreateLoad(i64, rsp);
      llvm::Value *address = builder.CreateAdd(sp, builder.getInt64(-8));
      llvm::Value *loaded = builder.CreateLoad(
          i64, builder.CreateIntToPtr(address, pointerType));
      auto *sink = new llvm::GlobalVariable(
          module, i64, false, llvm::GlobalValue::InternalLinkage,
          llvm::ConstantInt::get(i64, 0), "b4_post_reclaim_sink");
      builder.CreateStore(loaded, sink);
    }
    builder.CreateStore(builder.getInt64(1), rbx);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  runCase("post-reclaim [rsp-8] slot read rejects", true, false);
  runCase("no post-reclaim slot read control elides", false, true);
}

llvm::Function *buildDeferredReclaimEscapeCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rax, llvm::GlobalVariable *r10,
    llvm::GlobalVariable *r11, llvm::GlobalVariable *rbx,
    llvm::GlobalVariable *rdi, llvm::Function *calleeD8,
    llvm::Function *calleeD0, llvm::StringRef name, bool escapeToRdi) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  subtractDynamicStackPointer(builder, rsp, rax);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(calleeD8);
  if (escapeToRdi) {
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *pad = builder.CreateAdd(sp, builder.getInt64(8));
    builder.CreateStore(pad, rdi);
  }
  builder.CreateCall(calleeD0);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();
  return caller;
}

// B5：跨 otherCall 之前把 %pad = add %sp, 8 存入 @RDI 传给 0 栈参调用，
// outgoing 地址逃逸必须保守拒绝延迟回收。
void testClobberedPadDeferredReclaimRejectsOutgoingAddressEscape() {
  auto runCase = [](llvm::StringRef label, bool escape,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-b5-outgoing-escape", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *calleeD8 = buildCalleeWithStackBytes(
        module, rsp, "b5_callee_d8", 8);
    llvm::Function *calleeD0 = buildCalleeWithStackBytes(
        module, rsp, "b5_callee_d0", 0);
    llvm::Function *caller = buildDeferredReclaimEscapeCaller(
        module, rsp, rax, r10, r11, rbx, rdi, calleeD8, calleeD0,
        "b5_caller", escape);

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 read result");
    check(countStoresTo(*caller, rdi) == (escape ? 1 : 0),
          label.str() + ": outgoing escape store kept");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  runCase("outgoing pad address escape to RDI rejects", true, false);
  runCase("no outgoing escape control elides", false, true);
}

// M1：scalable vector store 不得触发 unsized getFixedValue 崩溃，且不能被
// 当作寄存器全宽覆写（callee-saved pop %rbx 必须因缺少本地覆写而保留）。
void testScalableVectorStoreSafeAndNotOverwrite() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-m1-scalable-store", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
  llvm::Function *sprintfChk = declareExternalVoid(module, "__sprintf_chk");
  auto *vectorType = llvm::VectorType::get(
      llvm::Type::getInt64Ty(context), llvm::ElementCount::getScalable(2));
  llvm::Constant *zeroVector = llvm::Constant::getNullValue(vectorType);

  // 驱动 computeCalleeClobberInfo 的 NoRead/MustOverwrite 前向检查。
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *scalableLeaf = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "scalable_leaf",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", scalableLeaf);
    llvm::IRBuilder<> builder(entry);
    builder.CreateStore(zeroVector, r8);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "scalable_caller",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(sprintfChk);
    popRegister(builder, rsp, r11);
    popRegister(builder, rsp, rbx);
    builder.CreateStore(zeroVector, rbx);
    builder.CreateRetVoid();
  }

  check(!llvm::verifyModule(module, &llvm::errs()),
        "scalable-vector module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "scalable store does not fake callee-saved overwrite");
  check(countLoadsOf(*caller, r10) == 1,
        "scalable store keeps pad push %r10 register read");
  check(countStoresTo(*caller, rbx) >= 2,
        "pop %rbx write and scalable store both kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "scalable-vector module verifies after the pass");
}

// M2：partial_write 的 BitOffset = UINT64_MAX 溢出解析（BitOffset+Width
// 回绕）不得被当作合法覆写，必须保守拒绝 NoReadBeforeOverwrite。
void testOverflowPartialWriteBitOffsetRejected() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-m2-partial-overflow", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  attachAbi(module);
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *badCallee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "overflow_partial_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", badCallee);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i64 = builder.getInt64Ty();
    llvm::Function *wideWrite =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
            module, pointerType, i64, 64, 64);
    builder.CreateCall(
        wideWrite,
        {r8, builder.getInt64(0),
         llvm::ConstantInt::get(i64, std::numeric_limits<uint64_t>::max())});
    llvm::Function *highBitWrite =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
            module, pointerType, builder.getInt1Ty(), 64, 1);
    builder.CreateCall(
        highBitWrite,
        {r8, builder.getInt1(false), builder.getInt64(63)});
    // 若溢出覆写被误判为已全宽覆写，这条读 @R8 会被覆盖掩码跳过。
    (void)builder.CreateLoad(i64, r8);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = buildNoReadReclaimCaller(
      module, rsp, rax, r11, r8, badCallee, "overflow_partial_caller",
      /*overwriteAfterCall=*/false, /*readAfterCall=*/false);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "overflow partial_write module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "overflow partial_write rejects NoRead summary");
  check(countLoadsOf(*caller, r11) == 1,
        "overflow partial_write keeps pad push %r11 read");
  check(countStoresTo(*caller, r8) >= 1,
        "overflow partial_write keeps pop %r8 write");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "overflow partial_write module verifies after the pass");
}

enum class RegisterTouchKind {
  ControlRet,
  AtomicRmw,
  AtomicCmpXchg,
  Memcpy,
};

// M3：指向 @reg 的 AtomicRMW/AtomicCmpXchg 与把 @reg 作为操作数的
// llvm.memcpy 都必须识别为寄存器读并 fail-closed 拒绝回收。
void testRegisterReadsAtomicAndHelperTouchesReject() {
  auto runCase = [](llvm::StringRef label, RegisterTouchKind kind,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-m3-register-read", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    attachAbi(module);
    llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
    llvm::Function *sprintfChk =
        declareExternalVoid(module, "__sprintf_chk");
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "m3_caller", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i64 = builder.getInt64Ty();
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(sprintfChk);
    popRegister(builder, rsp, r11);
    popRegister(builder, rsp, r8);
    switch (kind) {
    case RegisterTouchKind::ControlRet:
      break;
    case RegisterTouchKind::AtomicRmw:
      builder.CreateAtomicRMW(
          llvm::AtomicRMWInst::Add, r8, builder.getInt64(1),
          llvm::MaybeAlign(8), llvm::AtomicOrdering::SequentiallyConsistent);
      break;
    case RegisterTouchKind::AtomicCmpXchg:
      (void)builder.CreateAtomicCmpXchg(
          r8, builder.getInt64(0), builder.getInt64(1), llvm::MaybeAlign(8),
          llvm::AtomicOrdering::SequentiallyConsistent,
          llvm::AtomicOrdering::SequentiallyConsistent);
      break;
    case RegisterTouchKind::Memcpy: {
      auto *destination = new llvm::GlobalVariable(
          module, i64, false, llvm::GlobalValue::InternalLinkage,
          llvm::ConstantInt::get(i64, 0), "m3_memcpy_dst");
      llvm::FunctionCallee memcpyFn = module.getOrInsertFunction(
          "llvm.memcpy.p0.p0.i64",
          llvm::FunctionType::get(
              builder.getVoidTy(),
              {llvm::PointerType::get(context, 0),
               llvm::PointerType::get(context, 0), i64,
               builder.getInt1Ty()},
              false));
      builder.CreateCall(
          memcpyFn,
          {destination, r8, builder.getInt64(8), builder.getInt1(false)});
      break;
    }
    }
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  runCase("direct ret control elides", RegisterTouchKind::ControlRet, true);
  runCase("atomicrmw ptr @R8 read rejects",
          RegisterTouchKind::AtomicRmw, false);
  runCase("cmpxchg ptr @R8 read rejects",
          RegisterTouchKind::AtomicCmpXchg, false);
  runCase("llvm.memcpy arg @R8 read rejects",
          RegisterTouchKind::Memcpy, false);
}

// B5 内部函数收尾：内部 ExactUpperBound && Bytes%16==8 调用后紧跟普通
// 尾声 pop %rbx; ret，必须保守保留 pop 与补位 push。
void testInternalExactUpperBoundEpiloguePopKept() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-internal-exact-epilogue", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *callee = buildCalleeWithStackBytes(
      module, rsp, "epilogue_exact_callee", 8);
  auto *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "epilogue_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  // 普通函数序言保存 %rbx，调用内部 ExactUpperBound && Bytes%16==8 的
  // callee 后紧跟普通尾声 pop %rbx; ret。
  pushRegister(builder, rsp, rbx);
  builder.CreateCall(callee);
  popRegister(builder, rsp, rbx);
  builder.CreateRetVoid();

  check(!llvm::verifyModule(module, &llvm::errs()),
        "internal exact epilogue module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary = notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0 &&
            summary.PadPushesRewritten == 0,
        "ordinary epilogue pop %rbx keeps pad push");
  check(countStoresTo(*caller, rbx) == 1,
        "ordinary epilogue keeps pop %rbx write");
  check(summary.ReclaimLoadsRewritten == 0,
        "ordinary epilogue keeps pop %rbx reclaim load");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "internal exact epilogue module verifies after the pass");
}

enum class PostReclaimProbe {
  None,
  Sub32AliasRead,
  GepOldSlotRead,
  MultiBlockLoopLocalArg,
};

llvm::Function *buildPostReclaimArgCallee(llvm::Module &module,
                                          llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context),
      {llvm::Type::getInt64Ty(context)}, false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  builder.CreateRetVoid();
  return callee;
}

llvm::Function *buildPostReclaimProbeCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rax, llvm::GlobalVariable *r10,
    llvm::GlobalVariable *r11, llvm::GlobalVariable *rbx,
    llvm::GlobalVariable *rdi, llvm::Function *calleeD8,
    llvm::Function *calleeD0, llvm::Function *argCallee,
    llvm::StringRef name, PostReclaimProbe probe) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  subtractDynamicStackPointer(builder, rsp, rax);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(calleeD8);
  builder.CreateCall(calleeD0);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  if (probe == PostReclaimProbe::MultiBlockLoopLocalArg) {
    builder.CreateStore(builder.getInt64(1), rbx);
    llvm::BasicBlock *first =
        llvm::BasicBlock::Create(context, "loop_0", caller);
    builder.CreateBr(first);
    llvm::BasicBlock *current = first;
    for (int index = 0; index < 6; ++index) {
      builder.SetInsertPoint(current);
      llvm::Value *value = builder.CreateLoad(i64, rdi);
      llvm::Value *nextValue =
          builder.CreateAdd(value, builder.getInt64(index + 1));
      builder.CreateStore(nextValue, rdi);
      if (index + 1 < 6) {
        llvm::BasicBlock *next = llvm::BasicBlock::Create(
            context, "loop_" + std::to_string(index + 1), caller);
        builder.CreateBr(next);
        current = next;
      }
    }
    llvm::BasicBlock *dispatch =
        llvm::BasicBlock::Create(context, "loop_dispatch", caller);
    llvm::BasicBlock *exitCall =
        llvm::BasicBlock::Create(context, "local_arg_exit", caller);
    llvm::BasicBlock *exitRet =
        llvm::BasicBlock::Create(context, "ret_exit", caller);
    builder.CreateCondBr(builder.getInt1(false), first, dispatch);
    builder.SetInsertPoint(dispatch);
    builder.CreateCondBr(builder.getInt1(false), exitCall, exitRet);
    builder.SetInsertPoint(exitCall);
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *local = builder.CreateAdd(sp, builder.getInt64(-64));
    builder.CreateCall(argCallee, {local});
    builder.CreateRetVoid();
    builder.SetInsertPoint(exitRet);
    builder.CreateRetVoid();
    return caller;
  }
  if (probe == PostReclaimProbe::Sub32AliasRead) {
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *newSp = builder.CreateAdd(sp, builder.getInt64(-32));
    builder.CreateStore(newSp, rsp);
    llvm::Value *address = builder.CreateAdd(newSp, builder.getInt64(24));
    llvm::Value *loaded =
        builder.CreateLoad(i64, builder.CreateIntToPtr(address, pointerType));
    auto *sink = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantInt::get(i64, 0), name + "_sub32_sink");
    builder.CreateStore(loaded, sink);
  } else if (probe == PostReclaimProbe::GepOldSlotRead) {
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *base = builder.CreateIntToPtr(sp, pointerType);
    llvm::Value *slotPtr = builder.CreateGEP(
        builder.getInt8Ty(), base, builder.getInt64(-8));
    llvm::Value *loaded = builder.CreateLoad(i64, slotPtr);
    auto *sink = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::InternalLinkage,
        llvm::ConstantInt::get(i64, 0), name + "_gep_sink");
    builder.CreateStore(loaded, sink);
  }
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();
  return caller;
}

// B4：动态 SP 回收完成后的旧 outgoing 槽读护栏。sub $32,%rsp 后
// [new_sp+24] 别名命中 [-8,0) 与 gep(inttoptr %sp,-8) 都必须拒绝；
// 6 块纯寄存器循环 + 新帧局部 [-64] 传参属于旧区间外，不得误拒。
void testClobberedPadPostReclaimAliasAndMultiBlockLoop() {
  auto runCase = [](llvm::StringRef label, PostReclaimProbe probe,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-post-reclaim-probe", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *calleeD8 =
        buildCalleeWithStackBytes(module, rsp, "probe_callee_d8", 8);
    llvm::Function *calleeD0 =
        buildCalleeWithStackBytes(module, rsp, "probe_callee_d0", 0);
    llvm::Function *argCallee =
        buildPostReclaimArgCallee(module, "probe_arg_callee");
    llvm::Function *caller = buildPostReclaimProbeCaller(
        module, rsp, rax, r10, r11, rbx, rdi, calleeD8, calleeD0,
        argCallee, "post_reclaim_probe_caller", probe);

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 register read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };
  runCase("no post-reclaim probe control elides", PostReclaimProbe::None,
          true);
  runCase("sub $32 + [new_sp+24] alias slot read rejects",
          PostReclaimProbe::Sub32AliasRead, false);
  runCase("gep(inttoptr %sp, -8) slot read rejects",
          PostReclaimProbe::GepOldSlotRead, false);
  runCase("6-block register loop + local [-64] arg elides",
          PostReclaimProbe::MultiBlockLoopLocalArg, true);
}

// M2/M3：partial_write/read 解析器对 BitOffset=UINT64_MAX 必须返回
// nullopt（防止 BitOffset+Width 回绕），且畸形 notdec.partial_read
// 必须让 mustOverwriteBeforeRead 保守拒绝。
void testPartialIntrinsicParserOverflowAndMalformedMustOverwrite() {
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-partial-parser-overflow", context);
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *probe = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, "partial_parser_probe",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", probe);
    llvm::IRBuilder<> builder(entry);
    llvm::Function *writeFn =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
            module, pointerType, i64, 64, 64);
    llvm::CallInst *validWrite = builder.CreateCall(
        writeFn, {r8, builder.getInt64(0), builder.getInt64(0)});
    llvm::CallInst *overflowWrite = builder.CreateCall(
        writeFn,
        {r8, builder.getInt64(0),
         llvm::ConstantInt::get(
             i64, std::numeric_limits<uint64_t>::max())});
    check(notdec::bin2llvm::parseNativeRegisterPartialWrite(*validWrite)
              .has_value(),
          "partial_write parser accepts valid offset");
    check(!notdec::bin2llvm::parseNativeRegisterPartialWrite(*overflowWrite)
               .has_value(),
          "partial_write parser rejects BitOffset=UINT64_MAX");
    llvm::Function *readFn =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, pointerType, i64, 64, 64);
    llvm::CallInst *validRead = builder.CreateCall(
        readFn, {r8, builder.getInt64(0)});
    llvm::CallInst *overflowRead = builder.CreateCall(
        readFn,
        {r8, llvm::ConstantInt::get(
                 i64, std::numeric_limits<uint64_t>::max())});
    check(notdec::bin2llvm::parseNativeRegisterPartialRead(*validRead)
              .has_value(),
          "partial_read parser accepts valid offset");
    check(!notdec::bin2llvm::parseNativeRegisterPartialRead(*overflowRead)
               .has_value(),
          "partial_read parser rejects BitOffset=UINT64_MAX");
    builder.CreateRetVoid();
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-malformed-partial-read", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    attachAbi(module);
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *badCallee = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        "malformed_partial_read_callee", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", badCallee);
    llvm::IRBuilder<> builder(entry);
    llvm::Function *badRead =
        notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
            module, pointerType, i64, 64, 64);
    (void)builder.CreateCall(
        badRead,
        {r8, llvm::ConstantInt::get(
                 i64, std::numeric_limits<uint64_t>::max())});
    // 畸形 partial_read 之后的全宽覆写不得掩盖前面的读：旧的
    // MustOverwriteBeforeRead 若不识别畸形 read 会错误认为已覆写。
    builder.CreateStore(builder.getInt64(1), r8);
    builder.CreateRetVoid();

    llvm::Function *caller = buildNoReadReclaimCaller(
        module, rsp, rax, r11, r8, badCallee,
        "malformed_partial_read_caller", /*overwriteAfterCall=*/false,
        /*readAfterCall=*/true);
    check(!llvm::verifyModule(module, &llvm::errs()),
          "malformed partial_read module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == 0,
          "malformed partial_read rejects MustOverwrite summary");
    check(countLoadsOf(*caller, r11) == 1,
          "malformed partial_read keeps pad push %r11 read");
    check(!llvm::verifyModule(module, &llvm::errs()),
          "malformed partial_read module verifies after the pass");
  }
}

// B1：用户 ReturnSlots 明确声明 RDX 为返回槽时，标准外部调用不得再把
// RDX 当作纯 clobber 消除 push %rdx 补位。
void testReturnSlotsRdxBlocksExternalClobber() {
  auto runCase = [](llvm::StringRef label,
                    const std::optional<
                        notdec::bin2llvm::NativeExternalPrototype> &prototype,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-b1-return-slots-rdx", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
    llvm::GlobalVariable *r13 = createRegisterGlobal(module, "R13");
    attachAbi(module);
    llvm::Function *strtofFn = declareExternalVoid(module, "strtof");
    llvm::Function *snprintf = declareExternalVoid(module, "__snprintf_chk");
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "return_slots_rdx_caller",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(strtofFn);
    pushRegister(builder, rsp, rdx);
    pushRegister(builder, rsp, r13);
    builder.CreateCall(snprintf);
    addStackPointer(builder, rsp, 16);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    if (prototype) {
      options.ExternalPrototypes["strtof"] = *prototype;
    }
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, rdx) == (expectElided ? 0 : 1),
          label.str() + ": pad push %rdx register read result");
    check(countLoadsOf(*caller, r13) == 1,
          label.str() + ": real callee-saved push %r13 kept");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };
  using ValueType = notdec::bin2llvm::NativeExternalPrototype::ValueType;
  notdec::bin2llvm::NativeExternalPrototype returnsRdx;
  returnsRdx.FixedArgs = 1;
  returnsRdx.TypedParams = {ValueType::PointerSized};
  returnsRdx.ReturnSlots.push_back({"RDX", 0});
  runCase("default strtof prototype clobbers RDX", std::nullopt, true);
  runCase("user ReturnSlots [RDX] keeps push %rdx", returnsRdx, false);
}

// B1：用户显式覆写 error 原型 NoReturn=false 时，必须阻断 error 的
// 硬编码非零 status noreturn 判定。
void testUserNoReturnFalseOverrideBlocksErrorNoreturn() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-b1-error-noreturn-override", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  attachAbi(module);
  (void)declareExternalVoid(module, "error");
  llvm::Function *caller =
      buildFp80DoublePushBeforeError(module, rsp, rdi, /*status=*/1);

  check(!llvm::verifyModule(module, &llvm::errs()),
        "error NoReturn=false override module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  notdec::bin2llvm::NativeExternalPrototype overrideProto;
  overrideProto.NoReturn = false;
  options.ExternalPrototypes["error"] = overrideProto;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary =
      notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);

  check(summary.ClobberedPadPushesRewritten == 0,
        "user error NoReturn=false blocks hardcoded noreturn");
  check(countLoadsOf(*caller, rdi) == 2,
        "user error NoReturn=false keeps fp80 double push reads");
  check(countI80Stores(*caller) == 1,
        "user error NoReturn=false keeps fp80 i80 store");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "error NoReturn=false override module verifies after the pass");
}

llvm::Function *buildUnbalancedZeroStackCallee(llvm::Module &module,
                                               llvm::GlobalVariable *rsp,
                                               llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *callee = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  llvm::Value *sp = builder.CreateLoad(i64, rsp);
  llvm::Value *next = builder.CreateAdd(sp, builder.getInt64(-8));
  builder.CreateStore(next, rsp);
  builder.CreateRetVoid();
  return callee;
}

// B5：内部 D=0 但返回时 SP 未回到入口值的 callee 不得作为零栈参调用
// 被跨过，延迟回收必须保守拒绝。
void testUnbalancedZeroStackInternalCalleeRejectsDeferredReclaim() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-unbalanced-zero-arg", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  attachAbi(module);
  llvm::Function *calleeD8 =
      buildCalleeWithStackBytes(module, rsp, "unbalanced_callee_d8", 8);
  llvm::Function *unbalanced = buildUnbalancedZeroStackCallee(
      module, rsp, "unbalanced_zero_stack_callee");
  llvm::Function *caller = buildDeferredReclaimCaller(
      module, rsp, rax, r10, r11, rbx, calleeD8, unbalanced,
      "unbalanced_zero_stack_caller");

  check(!llvm::verifyModule(module, &llvm::errs()),
        "unbalanced zero-stack module verifies before the pass");
  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  (void)notdec::bin2llvm::runNativeFramePointerFold(module);
  auto summary =
      notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
  check(summary.ClobberedPadPushesRewritten == 0,
        "unbalanced zero-stack callee rejects deferred reclaim");
  check(countLoadsOf(*caller, r10) == 1,
        "unbalanced zero-stack callee keeps pad push %r10 read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "unbalanced zero-stack module verifies after the pass");
}

llvm::Function *buildDeferredReclaimGepEscapeCaller(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rax, llvm::GlobalVariable *r10,
    llvm::GlobalVariable *r11, llvm::GlobalVariable *rbx,
    llvm::GlobalVariable *rdi, llvm::Function *calleeD8,
    llvm::Function *calleeD0, llvm::StringRef name, bool escape) {
  llvm::LLVMContext &context = module.getContext();
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
  llvm::Function *caller = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *i64 = builder.getInt64Ty();
  auto *pointerType = llvm::PointerType::get(context, 0);
  subtractDynamicStackPointer(builder, rsp, rax);
  pushRegister(builder, rsp, r10);
  pushConstant(builder, rsp, 0);
  builder.CreateCall(calleeD8);
  if (escape) {
    llvm::Value *sp = builder.CreateLoad(i64, rsp);
    llvm::Value *base = builder.CreateIntToPtr(sp, pointerType);
    llvm::Value *escaped = builder.CreateGEP(
        builder.getInt8Ty(), base, builder.getInt64(8));
    builder.CreateStore(escaped, rdi);
  }
  builder.CreateCall(calleeD0);
  popRegister(builder, rsp, r11);
  popRegister(builder, rsp, rbx);
  builder.CreateStore(builder.getInt64(1), rbx);
  builder.CreateRetVoid();
  return caller;
}

// B5：verifyReclaim 必须追踪 IntToPtr/常量 GEP 指针偏移，经
// gep(inttoptr %sp, 8) 把 outgoing 区地址存到 @RDI 逃逸必须拒绝。
void testVerifyReclaimRejectsGepWrappedOutgoingEscape() {
  auto runCase = [](llvm::StringRef label, bool escape,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-verify-reclaim-gep-escape", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    attachAbi(module);
    llvm::Function *calleeD8 = buildCalleeWithStackBytes(
        module, rsp, "gep_escape_callee_d8", 8);
    llvm::Function *calleeD0 = buildCalleeWithStackBytes(
        module, rsp, "gep_escape_callee_d0", 0);
    llvm::Function *caller = buildDeferredReclaimGepEscapeCaller(
        module, rsp, rax, r10, r11, rbx, rdi, calleeD8, calleeD0,
        "gep_escape_caller", escape);

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 register read result");
    check(countStoresTo(*caller, rdi) == (escape ? 1 : 0),
          label.str() + ": escaped outgoing pointer store kept");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };
  runCase("gep(inttoptr %sp, 8) escape to @RDI rejects", true, false);
  runCase("no gep escape control elides", false, true);
}

// Blocker：在 call 之后、pop 回收之前先计算 %slot = add %sp, 8（以及
// %slotPtr = inttoptr(%slot) 形态），回收完成后再解引用该 SSA 值读旧
// 补位槽。hasPostReclaimOutgoingSlotRead 必须继承并换算回收前的 SP 派生
// deltas/ptrDeltas（call 处为 0、回收完成点 totalReclaim 为 16 → 8-16=-8），
// 命中旧 outgoing 区间 [-16,0) 保守拒绝；无该读的对照仍可消除。
void testClobberedPadPreReclaimDerivedSlotPointerReadRejected() {
  enum class PreReclaimProbe {
    None,
    IntAddThenPostIntToPtr,
    PreIntToPtr,
  };
  auto runCase = [](llvm::StringRef label, PreReclaimProbe probe,
                    bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-pre-reclaim-derived-slot-read",
                        context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
    llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
    llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
    attachAbi(module);
    llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
    llvm::Function *sprintfChk =
        declareExternalVoid(module, "__sprintf_chk");
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "pre_reclaim_derived_caller",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i64 = builder.getInt64Ty();
    auto *pointerType = llvm::PointerType::get(context, 0);
    subtractDynamicStackPointer(builder, rsp, rax);
    builder.CreateCall(extSetup);
    pushRegister(builder, rsp, r10);
    pushConstant(builder, rsp, 0);
    builder.CreateCall(sprintfChk);
    llvm::Value *slot = nullptr;
    llvm::Value *slotPtr = nullptr;
    if (probe != PreReclaimProbe::None) {
      llvm::Value *sp = builder.CreateLoad(i64, rsp);
      slot = builder.CreateAdd(sp, builder.getInt64(8));
      if (probe == PreReclaimProbe::PreIntToPtr) {
        slotPtr = builder.CreateIntToPtr(slot, pointerType);
      }
    }
    popRegister(builder, rsp, r11);
    popRegister(builder, rsp, rbx);
    if (probe == PreReclaimProbe::IntAddThenPostIntToPtr) {
      llvm::Value *loaded = builder.CreateLoad(
          i64, builder.CreateIntToPtr(slot, pointerType));
      auto *sink = new llvm::GlobalVariable(
          module, i64, false, llvm::GlobalValue::InternalLinkage,
          llvm::ConstantInt::get(i64, 0), "pre_reclaim_slot_sink");
      builder.CreateStore(loaded, sink);
    } else if (probe == PreReclaimProbe::PreIntToPtr) {
      llvm::Value *loaded = builder.CreateLoad(i64, slotPtr);
      auto *sink = new llvm::GlobalVariable(
          module, i64, false, llvm::GlobalValue::InternalLinkage,
          llvm::ConstantInt::get(i64, 0), "pre_reclaim_ptr_sink");
      builder.CreateStore(loaded, sink);
    }
    builder.CreateStore(builder.getInt64(1), rbx);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 1 : 0),
          label.str() + ": clobbered pad rewrite count");
    check(countLoadsOf(*caller, r10) == (expectElided ? 0 : 1),
          label.str() + ": pad push %r10 register read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  runCase("no pre-reclaim derived slot pointer control elides",
          PreReclaimProbe::None, true);
  runCase("pre-reclaim add %sp,8 then post-reclaim inttoptr load rejects",
          PreReclaimProbe::IntAddThenPostIntToPtr, false);
  runCase("pre-reclaim inttoptr pointer load after reclaim rejects",
          PreReclaimProbe::PreIntToPtr, false);
}

// Major：externalCallClobbersWithoutReadingInfo 对非变参 SysV/cdecl 标准
// 外部调用（strlen）必须把 RAX 判为不读而 clobber，使后置 pop %rax 回收
// 可判定为死值；变参 __snprintf_chk（即使显式提示 vararg_int_args=0）
// 仍读 AL，必须拒绝 RAX 放行并保留双补位 push。
void testExternalCallClobbersWithoutReadingRaxPop() {
  auto runCase = [](llvm::StringRef label, llvm::StringRef calleeName,
                    bool varArgHint, bool expectElided) {
    llvm::LLVMContext context;
    llvm::Module module("stack-pad-slot-external-clobber-rax", context);
    llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    attachAbi(module);
    llvm::Function *extSetup = declareExternalVoid(module, "ext_setup");
    llvm::Function *target = declareExternalVoid(module, calleeName);
    auto *type =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), false);
    llvm::Function *caller = llvm::Function::Create(
        type, llvm::GlobalValue::InternalLinkage, "external_clobber_rax_caller",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::Type *i64 = builder.getInt64Ty();
    auto *pointerType = llvm::PointerType::get(context, 0);
    llvm::Value *shared = builder.CreateLoad(i64, r8);
    llvm::Value *sp0 = builder.CreateLoad(i64, rsp);
    llvm::Value *sp1 = builder.CreateAdd(sp0, builder.getInt64(-8));
    builder.CreateStore(sp1, rsp);
    builder.CreateStore(shared, builder.CreateIntToPtr(sp1, pointerType));
    llvm::Value *sp2 = builder.CreateAdd(sp1, builder.getInt64(-8));
    builder.CreateStore(sp2, rsp);
    builder.CreateStore(shared, builder.CreateIntToPtr(sp2, pointerType));
    builder.CreateStore(
        llvm::ConstantInt::get(context, llvm::APInt(80, 0x1234)),
        builder.CreateIntToPtr(sp2, pointerType));
    builder.CreateCall(extSetup);
    popRegister(builder, rsp, rax);
    addStackPointer(builder, rsp, 8);
    builder.CreateCall(target);
    builder.CreateRetVoid();

    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies before the pass");
    notdec::bin2llvm::NativeStackPadSlotOptions options;
    options.Rewrite = true;
    if (varArgHint) {
      notdec::bin2llvm::NativeCallsiteHint hint;
      hint.Caller = "external_clobber_rax_caller";
      hint.Callee = calleeName;
      hint.Block = "entry";
      hint.Occurrence = 0;
      hint.VarArgIntArgs = 0;
      options.CallsiteHints = {hint};
    }
    (void)notdec::bin2llvm::runNativeFramePointerFold(module);
    auto summary =
        notdec::bin2llvm::runNativeStackPadSlotPhase(module, options);
    check(summary.ClobberedPadPushesRewritten == (expectElided ? 2 : 0),
          label.str() + ": fp80 double push rewrite count");
    check(countLoadsOf(*caller, r8) == (expectElided ? 0 : 1),
          label.str() + ": shared pad register read result");
    check(!llvm::verifyModule(module, &llvm::errs()),
          label.str() + ": module verifies after the pass");
  };

  runCase("non-vararg strlen clobbers RAX without reading pop %rax dead",
          "strlen", false, true);
  runCase("vararg __snprintf_chk hint 0 still rejects RAX", "__snprintf_chk",
          true, false);
}

} // namespace

int main() {
  testPadPushAndReclaim();
  testProloguePad();
  testProloguePadRejectsSubRspFrameBeforeStackArgs();
  testProloguePadRejectsImmediateStackArgs();
  testProloguePadRejectsOrdinaryMemoryStore();
  testProloguePadAfterRegisterMove();
  testSameRegisterSpillKept();
  testStackTopLocalReloadKept();
  testProloguePadAfterLifterHelper();
  testProloguePadDifferentRegisterEpilogue();
  testProloguePadEpilogueRegReadKept();
  testProloguePadSameReturnRegisterKept();
  testProloguePadEpilogueLocalReloadKept();
  testOutgoingArgSlotReclaim();
  testStatisticsOnly();
  testCrossBlockPad();
  testSharedPadDefs();
  testSameRegisterPadPop();
  testRealSaveAtReusedAddress();
  testFramePointerCalleePad();
  testFramePointerFoldInStatisticsMode();
  testScratchRbpIsNotIncomplete();
  testUnfoldedFramePointerStaysIncomplete();
  testTailCallThunkStackInputs();
  testClobberedPadDynamicAlloca();
  testClobberedPadCrossBlockPop();
  testClobberedPadLocalWriteKept();
  testClobberedPadInternalCallKept();
  testClobberedPadWrongRegisterClassKept();
  testClobberedPadPopRegisterReadKept();
  testClobberedPadLoopBackedgeWriteKept();
  testClobberedPadPopDeadViaKnownExternAndRet();
  testClobberedPadPopLiveIntoUnknownExternKept();
  testClobberedPadOutgoingAndEscapeKept();
  testKnownDCallsitePadDynamicAlloca();
  testLongDoubleTwoPushSharedLoad();
  testLongDoubleIntermediateReadKept();
  testLongDoubleWrongOffsetKept();
  testMustClobberCanaryRdxPush();
  testMayClobberSameBlockNoreturn();
  testMayClobberCrossBlockKept();
  testPreservesLeafR11DelayedReclaim();
  testCalleeSavedPopWithoutOverwriteKept();
  testUnknownExternalRdxPushKept();
  testSlotReuseUnrelatedPopDoesNotBlock();
  testMustClobberCanaryForwardedRdxPush();
  testMustOverwriteInternalCallRemovesR11Pad();
  testMustOverwriteReadFirstKept();
  testLongDoublePrepushedExtraReclaim();
  testLongDoublePopRecordRewriteReclaim();
  testClobberedFp80DoublePushEliminated();
  testFp80DoublePushObservedBeforeFpStoreKept();
  testClobberedPadInternalMustCallExternal();
  testClobberedPadInternalPartialExternalKept();
  testClobberedPadCoinductiveReclaimPopCycle();
  testCoinductiveReclaimPopSameRegSaveKept();
  testClobberedPadLoopBackedgeRealWriteKept();
  testClobberedPadReusedSlotOverwrittenAtOtherCallsite();
  testFp80DoublePushSharedLoadWithLiveThirdUserKeptSafe();
  testMustClobberWithTrailingMayClobberInternalCall();
  testMustClobberTrailingPureWriteLeafKept();
  testProloguePadEpilogueReclaimAcrossMultipleCalls();
  testProloguePadEpilogueReclaimRejectedWhenSlotOverwritten();
  testFp80DoublePushEliminatedBeforeNonZeroError();
  testFp80DoublePushPreservedBeforeZeroError();
  testClobberPadPushEliminatedAfterStrtofRdx();
  testCallsitePadNotUnmarkedByOtherBlockedPop();
  testProloguePadUnmarkedByKeptBlockedPop();
  testProloguePadRejectsStandaloneSubRspFrame();
  testProloguePadUnsafeInternalCalleeUnmarked();
  testProloguePadUnsafeNonExactKnownInternalCalleeUnmarked();
  testUnsupportedAbiSkipped();
  testHintedVarArgStackBytesElidesPad();
  testHintedVarArgIntArgsElidesPad();
  testHintedVarArgWrongStackBytesKept();
  testHintedVarArgMissingBlockFallbackElidesPad();
  testHintedVarArgMissingBlockAmbiguousKept();
  testHintedVarArgFuncOccurrenceDriftMatchesSecond();
  testHintedVarArgFuncOccurrenceOutOfRangeWarns();
  testHintedVarArgBlockConflictFuncOccurrenceWins();
  testFp80DeadAfterLargeLeafElided();
  testFp80DeadAfterVarargHintZeroElided();
  testFp80DeadAfterVarargHintOneKept();
  testFp80DeadAfterVarargHintZeroRaxKept();
  testFp80DoublePushCrossBlockDiamondElided();
  testFp80DoublePushCrossBlockSlotReadKept();
  testCallsitePadBetweenVarargArgsKept();
  testCallsitePadLiveReturnValueRewrittenForExactCallee();
  testCallsitePadNonOutputClobberRewritten();
  testCallsitePadDiamondClobberRewritten();
  testCallsitePadDiamondLocalWriteRewrittenForExactCallee();
  testCallsitePadCalleeSavedLocalWriteRewrittenForExactCallee();
  testCallsitePadFipaRaPreservedLeafRewrittenForExactCallee();
  testCallsitePadEntryAbiInputRewrittenForExactCallee();
  testCallsitePadEntryNonInputRewritten();
  testCallsitePadIndirectCallClobberRewrittenForExactCallee();
  testCallsitePadExternalRaxReturnValueRewrittenForExactCallee();
  testCallsitePadMayExternalClobberInternalRewrittenForExactCallee();
  testCallsitePadSandwichedEntryValueKept();
  testVarargPrologueCalleePadSkipped();
  testPrologueRaxPadEscapedToCall();
  testPrologueRaxPadVarargPrologueKept();
  testPrologueRaxPadVarargMetadataKept();
  testPrologueRaxPadAbiArgumentRegisterKept();
  testPrologueRaxPadLocallyModifiedRaxKept();
  testPrologueRaxPadReadBeforeInitializationKept();
  testCallsitePadExactUpperBoundLiveValuesRewritten();
  testPreFrameIntegerOnlyVarArgCalleePadSkipped();
  testPreFramePackedGpFpVarArgCalleePadSkipped();
  testCalleeTailCallCompletenessMarksIncomplete();
  testCalleeExternalTailCallWithoutTypedParamsMarksIncomplete();
  testCalleeIntegerEntryStackPointerEscapeMarksEscaped();
  testCalleeIntegerEntryStackPointerEscapeReturnAndPhi();
  testCalleeDynamicEntryStackPointerReadMarksIncomplete();
  testCalleeLoopPhiAndTaintBudgetMarkIncomplete();
  testCalleeVolatileAtomicAndWideStackArgReadsCounted();
  testCalleeRelativeStackPointerAccessMarksIncomplete();
  testKnownDHitAllowsPadStoreRejectsLiveValueOnNonExactExternal();
  testCallsitePadSandwichedExactCalleeStillKept();
  testCalleeIntegerEscapeTraversesUnresolvedBinary();
  testCalleeDynamicStackPointerTaintConsumersMarkIncomplete();
  testCalleeRbpStoreStackEscapeAndDynamicTaint();
  testCalleeSavedPopDeadViaStackChkFailElided();
  testCalleeSavedPopDeadViaAbortElided();
  testCalleeSavedPopDeadViaUnderscoreExitElided();
  testCalleeSavedPopDeadViaAssertFailElided();
  testHintedIndirectCalleeSavedPopElided();
  testCalleeSavedPopCrossFrameNoreturnKept();
  testCallerSavedBadOffsetsRejectedPopNotReclaimed();
  testFp80DoublePushPreservedBeforeHighBitsOnlyErrorStatus();
  testFp80DoublePushPartialWriteErrorStatus();
  testCalleeSavedPopDirectRetKept();
  testCalleeSavedPopReadBeforeOverwriteKept();
  testCalleeSavedSameRegPushPopKept();
  testNonEntryCalleeSavedSameRegPushPopKeptByBadOffsets();
  testCalleeSavedPopMixedOverwriteAndDirectRetKept();
  testExactUpperBoundInternalCalleeIgnoresConflictingHint();
  testLargeCfgExitPadEliminatedByForwardSearch();
  testLoopBackedgeSameSlotLoadKeepsPad();
  testClobberedPadDeferredReclaimAcrossZeroArgCall();
  testClobberedPadDeferredReclaimAllowsHigherFrameRead();
  testClobberedPadDeferredReclaimRejectsSecondCallee();
  testClobberedPadDeferredReclaimRejectsLiveCalleeSavedPath();
  testClobberedPadDeferredReclaimRejectsOutgoingSlotRead();
  testClobberedPadDeferredReclaimUserZeroArgExternalPrototype();
  testNoReadBeforeOverwriteCalleeElidesPad();
  testNoReadBeforeOverwriteRejectsReadOrUnknownCallee();
  testNoReadBeforeOverwriteRejectsCallerReadAfterCall();
  testNoReadBeforeOverwriteCalleeSavedPopStillRejected();
  testExternalPrototypeOverrideBlocksNoReadSummary();
  testExternalClobberWithoutReadingHonorsPrototypeAbi();
  testZeroStackArgCallRejectsNonSysVConventions();
  testClobberedPadDynamicReclaimRejectsPostReclaimSlotRead();
  testClobberedPadDeferredReclaimRejectsOutgoingAddressEscape();
  testScalableVectorStoreSafeAndNotOverwrite();
  testOverflowPartialWriteBitOffsetRejected();
  testRegisterReadsAtomicAndHelperTouchesReject();
  testInternalExactUpperBoundEpiloguePopKept();
  testClobberedPadPostReclaimAliasAndMultiBlockLoop();
  testPartialIntrinsicParserOverflowAndMalformedMustOverwrite();
  testReturnSlotsRdxBlocksExternalClobber();
  testUserNoReturnFalseOverrideBlocksErrorNoreturn();
  testUnbalancedZeroStackInternalCalleeRejectsDeferredReclaim();
  testVerifyReclaimRejectsGepWrappedOutgoingEscape();
  testClobberedPadPreReclaimDerivedSlotPointerReadRejected();
  testExternalCallClobbersWithoutReadingRaxPop();
  if (Failures != 0) {
    std::cerr << Failures << " failure(s)\n";
    return 1;
  }
  std::cout << "native_stack_pad_slot_test passed\n";
  return 0;
}
