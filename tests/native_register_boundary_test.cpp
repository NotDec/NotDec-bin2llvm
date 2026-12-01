#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

#include <iostream>
#include <string>

namespace {

bool expect(bool condition, const char *message) {
  if (!condition) {
    std::cerr << "FAIL: " << message << '\n';
  }
  return condition;
}

bool verifyOk(llvm::Module &module, const char *message) {
  std::string error;
  llvm::raw_string_ostream os(error);
  if (!llvm::verifyModule(module, &os)) {
    return true;
  }
  os.flush();
  std::cerr << message << "\n" << error << '\n';
  return false;
}

llvm::GlobalVariable *createRegisterGlobal(llvm::Module &module,
                                           const std::string &name,
                                           llvm::Type *type) {
  llvm::LLVMContext &context = module.getContext();
  auto *global = new llvm::GlobalVariable(
      module, type, false, llvm::GlobalValue::ExternalLinkage, nullptr, name);
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "space=register"),
      llvm::MDString::get(context, "offset=0"),
      llvm::MDString::get(context,
                          "size=" + std::to_string(type->getPrimitiveSizeInBits() / 8)),
      llvm::MDString::get(context, "name=" + name),
  };
  global->setMetadata("notdec.register", llvm::MDNode::get(context, fields));
  return global;
}

bool testNamesAndKinds() {
  using notdec::bin2llvm::NativeRegisterBoundaryKind;
  bool ok = true;
  for (NativeRegisterBoundaryKind kind :
       {NativeRegisterBoundaryKind::Entry, NativeRegisterBoundaryKind::CallIn,
        NativeRegisterBoundaryKind::CallOut, NativeRegisterBoundaryKind::Exit}) {
    std::string name =
        notdec::bin2llvm::nativeRegisterBoundaryName(kind, 64);
    ok &= expect(notdec::bin2llvm::isNativeRegisterBoundaryName(name),
                 "boundary name not recognized");
    ok &= expect(notdec::bin2llvm::nativeRegisterBoundaryKindOf(name) == kind,
                 "boundary kind round trip failed");
  }
  ok &= expect(!notdec::bin2llvm::isNativeRegisterBoundaryName(
                   "notdec.reg.extract.i64.i32"),
               "value range helper misdetected as boundary");
  ok &= expect(!notdec::bin2llvm::isNativeRegisterBoundaryName(
                   "notdec.register.entry.i64"),
               "native.register namespace misdetected as boundary");
  return ok;
}

bool testCreateAndParse() {
  using namespace notdec::bin2llvm;
  llvm::LLVMContext context;
  llvm::Module module("native-register-boundary", context);
  llvm::GlobalVariable *rax = createRegisterGlobal(
      module, "RAX", llvm::Type::getInt64Ty(context));
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {i32Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "boundary_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  (void)function->getArg(0);

  llvm::CallInst *entryNode = createNativeRegisterBoundary(
      builder, NativeRegisterBoundaryKind::Entry, rax,
      rax->getValueType(), 64, 0, nullptr, "rax.entry");
  llvm::CallInst *callIn = createNativeRegisterBoundary(
      builder, NativeRegisterBoundaryKind::CallIn, rax, rax->getValueType(), 64,
      0, entryNode, "rax.call_in", /*callsiteId=*/41);
  llvm::Value *low32 = builder.CreateTrunc(entryNode, i32Type, "low32");
  llvm::CallInst *callOut = createNativeRegisterBoundary(
      builder, NativeRegisterBoundaryKind::CallOut, rax, i32Type, 32, 32,
      low32, "rax.call_out", /*callsiteId=*/41);
  llvm::CallInst *exitNode = createNativeRegisterBoundary(
      builder, NativeRegisterBoundaryKind::Exit, rax, i32Type, 32, 32, callOut,
      "rax.exit");
  llvm::FunctionCallee plainCallee = module.getOrInsertFunction(
      "plain_callee", llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                              {}, false));
  auto *plainCall = builder.CreateCall(plainCallee, {});
  builder.CreateRetVoid();

  bool ok = true;
  ok &= expect(callIn->getType()->isVoidTy(), "call_in must be void");
  ok &= expect(exitNode->getType()->isVoidTy(), "exit must be void");
  ok &= expect(entryNode->getType()->isIntegerTy(64),
               "entry must return i64");
  ok &= expect(callOut->getType()->isIntegerTy(32),
               "call_out must return its lane type");

  auto parsedEntry = parseNativeRegisterBoundary(*entryNode);
  auto parsedCallIn = parseNativeRegisterBoundary(*callIn);
  auto parsedCallOut = parseNativeRegisterBoundary(*callOut);
  auto parsedExit = parseNativeRegisterBoundary(*exitNode);

  ok &= expect(parsedEntry.has_value(), "entry boundary did not parse");
  ok &= expect(parsedCallIn.has_value(), "call_in boundary did not parse");
  ok &= expect(parsedCallOut.has_value(), "call_out boundary did not parse");
  ok &= expect(parsedExit.has_value(), "exit boundary did not parse");
  if (parsedEntry && parsedCallIn && parsedCallOut && parsedExit) {
    ok &= expect(parsedEntry->Kind == NativeRegisterBoundaryKind::Entry &&
                     parsedEntry->Global == rax &&
                     parsedEntry->BitOffset == 0 &&
                     parsedEntry->BitWidth == 64 &&
                     parsedEntry->Value == nullptr,
                 "entry boundary fields wrong");
    ok &= expect(parsedCallIn->Kind == NativeRegisterBoundaryKind::CallIn &&
                     parsedCallIn->Value == entryNode,
                 "call_in boundary fields wrong");
    ok &= expect(parsedCallOut->Kind == NativeRegisterBoundaryKind::CallOut &&
                     parsedCallOut->BitOffset == 32 &&
                     parsedCallOut->BitWidth == 32 &&
                     parsedCallOut->Value == low32,
                 "call_out boundary fields wrong");
    ok &= expect(parsedCallIn->CallsiteId == 41 &&
                     parsedCallOut->CallsiteId == 41,
                 "call boundary callsite id wrong");
    ok &= expect(getNativeRegisterCallsiteId(*callIn) == 41 &&
                     getNativeRegisterCallsiteId(*callOut) == 41,
                 "call boundary callsite metadata wrong");
    ok &= expect(parsedExit->Kind == NativeRegisterBoundaryKind::Exit &&
                     parsedExit->BitOffset == 32 &&
                     parsedExit->BitWidth == 32 &&
                     parsedExit->Value == callOut,
                 "exit boundary fields wrong");
  }

  // 纯值节点允许 DCE；锚点必须带副作用（inaccessiblemem readwrite）。
  auto *entryFunction = entryNode->getCalledFunction();
  auto *callInFunction = callIn->getCalledFunction();
  auto *callOutFunction = callOut->getCalledFunction();
  auto *exitFunction = exitNode->getCalledFunction();
  ok &= expect(entryFunction != nullptr && entryFunction->doesNotAccessMemory(),
               "entry node must be readnone");
  // call_out 是"调用后寄存器状态"读：不能标 readnone，否则会被 CSE/上提；
  // 保留 inaccessiblemem(read) + nounwind/willreturn，无人使用时仍可 DCE。
  ok &= expect(callOutFunction != nullptr &&
                   !callOutFunction->doesNotAccessMemory() &&
                   callOutFunction->onlyAccessesInaccessibleMemory() &&
                   callOutFunction->onlyReadsMemory(),
               "call_out node must be an inaccessiblemem read");
  ok &= expect(callInFunction != nullptr &&
                   !callInFunction->doesNotAccessMemory() &&
                   callInFunction->onlyAccessesInaccessibleMemory(),
               "call_in node must be an inaccessiblemem anchor");
  ok &= expect(exitFunction != nullptr &&
                   !exitFunction->doesNotAccessMemory() &&
                   exitFunction->onlyAccessesInaccessibleMemory(),
               "exit node must be an inaccessiblemem anchor");
  ok &= expect(entryFunction->hasFnAttribute(llvm::Attribute::NoUnwind) &&
                   entryFunction->hasFnAttribute(llvm::Attribute::WillReturn),
               "entry node lost nounwind/willreturn");
  ok &= expect(callInFunction->hasFnAttribute(llvm::Attribute::NoUnwind) &&
                   callInFunction->hasFnAttribute(llvm::Attribute::WillReturn),
               "call_in node lost nounwind/willreturn");

  // 声明是模块内唯一一份：同一 (kind, width) 重复请求拿到同一个 Function。
  llvm::Function *again = getOrInsertNativeRegisterBoundary(
      module, NativeRegisterBoundaryKind::Entry, rax->getType(),
      rax->getValueType(), 64);
  ok &= expect(again == entryFunction, "entry declaration was not reused");
  ok &= expect(module.getFunction("notdec.reg.entry.i64") != nullptr,
               "entry declaration name wrong");


  ok &= expect(!parseNativeRegisterBoundary(*plainCall).has_value(),
               "non-boundary call parsed as boundary");

  return ok && verifyOk(module, "module failed verifier after boundary test");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testNamesAndKinds();
  ok &= testCreateAndParse();
  return ok ? 0 : 1;
}
