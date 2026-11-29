#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"
#include "notdec-bin2llvm/passes/stack/NativeStackPadSlot.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <cstdlib>
#include <iostream>
#include <string>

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

} // namespace

int main() {
  testPadPushAndReclaim();
  testProloguePad();
  testSameRegisterSpillKept();
  testStackTopLocalReloadKept();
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
  testUnsupportedAbiSkipped();
  if (Failures != 0) {
    std::cerr << Failures << " failure(s)\n";
    return 1;
  }
  std::cout << "native_stack_pad_slot_test passed\n";
  return 0;
}
