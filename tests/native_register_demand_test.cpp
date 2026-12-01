#include "RegisterTestHarness.h"

#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"

#include "llvm/ADT/Twine.h"

#include <map>
#include <string>

namespace {

const notdec::bin2llvm::NativeRegisterDemandFunctionFacts *
functionFacts(const notdec::bin2llvm::NativeRegisterDemandSummary &summary,
              llvm::StringRef name) {
  for (const auto &function : summary.Functions) {
    if (function.FunctionName == name) {
      return &function;
    }
  }
  return nullptr;
}

const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *
registerFacts(const notdec::bin2llvm::NativeRegisterDemandFunctionFacts &function,
              llvm::StringRef name) {
  auto it = function.Registers.find(name.str());
  return it == function.Registers.end() ? nullptr : &it->second;
}

bool maskEquals(const llvm::APInt &mask, unsigned width, uint64_t expected) {
  if (mask.getBitWidth() == width && mask.getZExtValue() == expected) {
    return true;
  }
  llvm::errs() << "mask mismatch: expected 0x"
               << llvm::Twine::utohexstr(expected) << " got bw="
               << mask.getBitWidth() << " 0x";
  llvm::SmallVector<char, 32> text;
  mask.toStringUnsigned(text, 16);
  llvm::errs() << llvm::StringRef(text.data(), text.size()) << "\n";
  return false;
}

// 跨函数：callee 入口读 RDI（有 sink）⇒ EntryDemanded；caller 用本地常量传参
// ⇒ caller 自己不需要 RDI 入口；caller 用 callee 的 RAX 返回值 ⇒ callee LiveOut。
bool testCrossFunctionDemand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-cross-function", context);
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
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterDemandOptions options;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);

  const auto *calleeFacts = functionFacts(summary, "callee");
  const auto *callerFacts = functionFacts(summary, "caller");
  bool ok = true;
  ok &= expect(calleeFacts != nullptr, "callee demand facts missing");
  ok &= expect(callerFacts != nullptr, "caller demand facts missing");
  ok &= expect(summary.IrUnchanged, "demand analysis modified the module");
  if (calleeFacts != nullptr) {
    const auto *rdiFacts = registerFacts(*calleeFacts, "RDI");
    ok &= expect(rdiFacts != nullptr, "callee RDI facts missing");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64,
                                ~0ULL),
                 "callee RDI entry was not fully demanded");
    const auto *raxFacts = registerFacts(*calleeFacts, "RAX");
    ok &= expect(raxFacts != nullptr, "callee RAX facts missing");
    ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, ~0ULL),
                 "callee RAX live-out did not follow caller demand");
  }
  if (callerFacts != nullptr) {
    const auto *rdiFacts = registerFacts(*callerFacts, "RDI");
    ok &= expect(rdiFacts != nullptr, "caller RDI facts missing");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, 0),
                 "caller RDI entry was demanded although it passed a constant");
    const auto *raxFacts = registerFacts(*callerFacts, "RAX");
    ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->BoundaryRead, 64, 0),
                 "internal call rare-return turned into a boundary read");
  }
  // 需求事实喂给 shape 规则后，callee 的接口必须正好是 (RDI) -> RAX。
  const notdec::bin2llvm::NativeRegisterDemandShapeFacts *calleeShape = nullptr;
  for (const auto &shape : summary.Shapes) {
    if (shape.FunctionName == "callee") {
      calleeShape = &shape;
    }
  }
  ok &= expect(calleeShape != nullptr, "callee demand shape missing");
  ok &= expect(calleeShape != nullptr && calleeShape->Params == 1 &&
                   calleeShape->Returns == 1,
               "callee demand shape is not (RDI) -> RAX");
  return ok && verifyOk(module, "module failed verifier after cross function demand");
}

// 死读：入口被读但结果没有任何可观察 sink ⇒ EntryDemanded = 0。
bool testDeadEntryReadIsNotDemanded() {
  llvm::LLVMContext context;
  llvm::Module module("demand-dead-entry", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "dead_read", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *input = loadRegister(builder, rsi, "RSI", "dead");
  builder.CreateICmpEQ(input, llvm::ConstantInt::get(
                                  llvm::Type::getInt64Ty(context), 0));
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  const auto *facts = functionFacts(summary, "dead_read");
  bool ok = expect(facts != nullptr, "dead read facts missing");
  if (facts != nullptr) {
    const auto *rsiFacts = registerFacts(*facts, "RSI");
    ok &= expect(rsiFacts != nullptr, "dead read RSI facts missing");
    ok &= expect(rsiFacts != nullptr &&
                     maskEquals(rsiFacts->EntryDemanded, 64, 0),
                 "dead entry read was demanded");
  }
  return ok && verifyOk(module, "module failed verifier after dead entry read");
}

// 外部调用后的读：ABI 输出（RAX）走调用返回值，非输出（R8）落边界读。
bool testExternalCallBoundaryRead() {
  llvm::LLVMContext context;
  llvm::Module module("demand-external-boundary", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_callee", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(external);
  llvm::Value *returned = loadRegister(builder, rax, "RAX", "returned");
  builder.CreateStore(returned, sink);
  llvm::Value *other = loadRegister(builder, r8, "R8", "other");
  builder.CreateStore(other, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  const auto *facts = functionFacts(summary, "external_caller");
  bool ok = expect(facts != nullptr, "external caller facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    const auto *r8Facts = registerFacts(*facts, "R8");
    ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->ExternalReturn, 64, ~0ULL),
                 "external RAX return bits were not routed to the call result");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->BoundaryRead, 64, 0),
                 "external RAX return bits turned into a boundary read");
    ok &= expect(r8Facts != nullptr && maskEquals(r8Facts->BoundaryRead, 64, ~0ULL),
                 "non-ABI post-external-call read did not become a boundary read");
  }
  return ok && verifyOk(module, "module failed verifier after external boundary");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testCrossFunctionDemand();
  ok &= testDeadEntryReadIsNotDemanded();
  ok &= testExternalCallBoundaryRead();
  return ok ? 0 : 1;
}
