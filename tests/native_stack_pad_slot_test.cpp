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

// 主函数：补位 push(%R10) + 栈参数 push(0) + call + 两次 pop 回收。
llvm::Function *buildCaller(llvm::Module &module, llvm::GlobalVariable *rsp,
                            llvm::GlobalVariable *r10,
                            llvm::GlobalVariable *r11) {
  llvm::LLVMContext &context = module.getContext();
  llvm::FunctionCallee callee = module.getFunction("callee");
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
  options.RewriteReclaims = true;
  auto summary = notdec::bin2llvm::runNativeStackPadSlot(module, options);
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

// 默认形态：只删补位 push 的 store，回收 pop 原样保留（pop 的寄存器写是下游的
// 定义，删掉会把下游变成新的寄存器读）。
void testPadPushOnlyByDefault() {
  llvm::LLVMContext context;
  llvm::Module module("stack-pad-slot-push-only", context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  (void)createRegisterGlobal(module, "RDI");
  attachAbi(module);
  buildCallee(module, rsp);
  llvm::Function *caller = buildCaller(module, rsp, r10, r11);

  notdec::bin2llvm::NativeStackPadSlotOptions options;
  options.Rewrite = true;
  auto summary = notdec::bin2llvm::runNativeStackPadSlot(module, options);

  check(summary.PadPushesFound == 1, "pad push found in default mode");
  check(summary.PadPushesRewritten == 1, "pad push rewritten in default mode");
  check(summary.ReclaimLoadsRewritten == 0, "reclaim pops kept in default mode");
  check(countLoadsOf(*caller, r10) == 0, "pad push register read removed");
  check(countStoresTo(*caller, r11) == 1, "reclaim register write kept");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "module verifies after the push-only rewrite");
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
  auto summary = notdec::bin2llvm::runNativeStackPadSlot(module, options);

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
  auto summary = notdec::bin2llvm::runNativeStackPadSlot(module, options);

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
  auto summary = notdec::bin2llvm::runNativeStackPadSlot(module, options);

  check(summary.PadSlotsFound == 1, "statistics still see the pad slot");
  check(summary.PadPushesRewritten == 0, "statistics mode does not rewrite");
  check(countLoadsOf(*caller, r10) == 1, "IR unchanged in statistics mode");
}

} // namespace

int main() {
  testPadPushAndReclaim();
  testPadPushOnlyByDefault();
  testProloguePad();
  testSameRegisterSpillKept();
  testStatisticsOnly();
  if (Failures != 0) {
    std::cerr << Failures << " failure(s)\n";
    return 1;
  }
  std::cout << "native_stack_pad_slot_test passed\n";
  return 0;
}
