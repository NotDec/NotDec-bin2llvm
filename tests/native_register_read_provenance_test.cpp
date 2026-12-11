#include "notdec-bin2llvm/passes/register/RegisterReadProvenance.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"

#include <iostream>
#include <string>

namespace {

llvm::GlobalVariable *createRegisterGlobal(llvm::Module &module,
                                           llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  auto *global = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, name);
  global->setMetadata(
      "notdec.register",
      llvm::MDNode::get(context, {llvm::MDString::get(context, "name=RAX")}));
  return global;
}

llvm::LoadInst *createEntryRead(llvm::Module &module,
                                llvm::GlobalVariable *global,
                                llvm::IRBuilder<> &builder,
                                llvm::StringRef name) {
  llvm::LLVMContext &context = module.getContext();
  llvm::LoadInst *load = builder.CreateLoad(global->getValueType(), global,
                                            name);
  load->setMetadata(
      "notdec.register",
      llvm::MDNode::get(context, {llvm::MDString::get(context, "name=RAX")}));
  load->setMetadata("notdec.register.summary_ssa.entry",
                    llvm::MDNode::get(
                        context, {llvm::MDString::get(context, "true")}));
  return load;
}

} // namespace

// Positive causal case: read returned from causal_mid, stored in
// causal_main before the variadic __fprintf_chk call (never passed as a
// direct argument), so the hint must be causal=store_before_call and
// point at causal_main's call, with func_occurrence=0.
bool testCausalStoreBeforeCallHint() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-causal-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  llvm::Function *mid = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "causal_mid", module);
  llvm::IRBuilder<> midBuilder(
      llvm::BasicBlock::Create(context, "entry", mid));
  llvm::LoadInst *read =
      createEntryRead(module, rax, midBuilder, "causal_read");
  midBuilder.CreateRet(read);

  llvm::Function *fprintfChk = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);

  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "causal_main", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::CallInst *midCall = builder.CreateCall(mid, {}, "mid_call");
  llvm::AllocaInst *slot = builder.CreateAlloca(i64, nullptr, "slot");
  builder.CreateStore(midCall, slot);
  builder.CreateCall(fprintfChk, {builder.getInt64(0)});
  builder.CreateRet(builder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  const char *needles[] = {"variadic_callsite caller=causal_main",
                           "block=entry",
                           "callee=__fprintf_chk",
                           "occurrence=0",
                           "func_occurrence=0",
                           "causal=store_before_call"};
  for (const char *needle : needles) {
    if (text.find(needle) == std::string::npos) {
      std::cerr << "causal store_before_call hint missing '" << needle
                << "':\n"
                << text << "\n";
      return false;
    }
  }
  return true;
}

// Negative causal case: the read only flows into a compare/branch
// (control sink). Even though the function contains an unrelated variadic
// call, no variadic_callsite hint may be fabricated.
bool testControlOnlyReadNoHint() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-control-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  llvm::Function *fprintfChk = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);

  llvm::Function *fn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "control_fn", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", fn);
  llvm::BasicBlock *thenBlock =
      llvm::BasicBlock::Create(context, "then", fn);
  llvm::BasicBlock *merge = llvm::BasicBlock::Create(context, "merge", fn);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *read = createEntryRead(module, rax, builder, "control_read");
  llvm::Value *cond = builder.CreateICmpEQ(read, builder.getInt64(0));
  builder.CreateCondBr(cond, thenBlock, merge);
  builder.SetInsertPoint(thenBlock);
  builder.CreateCall(fprintfChk, {builder.getInt64(0)});
  builder.CreateBr(merge);
  builder.SetInsertPoint(merge);
  builder.CreateRet(builder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  if (text.find("variadic_callsite") != std::string::npos ||
      text.find("indirect_callsite") != std::string::npos ||
      text.find("semantic override hints:") != std::string::npos) {
    std::cerr << "control-only read fabricated a semantic hint:\n"
              << text << "\n";
    return false;
  }
  return true;
}

// 两条读：一条经返回链到达导出函数返回（observed），一条只到没人用的调用
// 结果（unobserved/dead）。
int main() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  // observed_mid: 读 RAX 并返回；root 把返回值再返回（ABI sink）。
  llvm::Function *observedMid = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "observed_mid", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", observedMid));
  llvm::LoadInst *observedRead =
      createEntryRead(module, rax, builder, "observed_read");
  builder.CreateRet(observedRead);

  // dead_mid: 读 RAX 并返回；调用点忽略返回值。
  llvm::Function *deadMid = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "dead_mid", module);
  llvm::IRBuilder<> deadBuilder(
      llvm::BasicBlock::Create(context, "entry", deadMid));
  llvm::LoadInst *deadRead =
      createEntryRead(module, rax, deadBuilder, "dead_read");
  deadBuilder.CreateRet(deadRead);

  llvm::Function *root = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "root", module);
  llvm::IRBuilder<> rootBuilder(
      llvm::BasicBlock::Create(context, "entry", root));
  llvm::CallInst *observedCall =
      rootBuilder.CreateCall(observedMid, {}, "observed_call");
  rootBuilder.CreateCall(deadMid, {}, "");
  rootBuilder.CreateRet(observedCall);

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  const auto &reads = analysis.reads();
  bool ok = reads.size() == 2;
  if (!ok) {
    std::cerr << "unexpected read count: " << reads.size() << "\n";
    return 1;
  }
  int observed = 0;
  int unobserved = 0;
  for (const auto &read : reads) {
    if (read.Unobserved) {
      ++unobserved;
      continue;
    }
    ++observed;
    bool hasAbiReturn = false;
    for (const auto &root : read.Roots) {
      hasAbiReturn |=
          root.Kind ==
          notdec::bin2llvm::RegisterReadRootKind::AbiReturn;
    }
    ok &= hasAbiReturn;
  }
  ok &= observed == 1 && unobserved == 1;
  const auto &summary = analysis.summary();
  ok &= summary.Reads == 2 && summary.Unobserved == 1;
  ok &= summary.EntryReads == 2;
  ok &= summary.Units.count("RAX") != 0;
  if (!ok) {
    std::cerr << "unexpected provenance summary\n";
    analysis.print(llvm::errs());
    return 1;
  }
  std::string text;
  llvm::raw_string_ostream stream(text);
  if (!analysis.printTrace("dead_mid:dead_read", stream)) {
    std::cerr << "trace did not find dead_mid:dead_read\n";
    return 1;
  }
  if (text.find("dead") == std::string::npos) {
    std::cerr << "trace did not report a dead root:\n" << text << "\n";
    return 1;
  }
  if (!testCausalStoreBeforeCallHint() || !testControlOnlyReadNoHint()) {
    return 1;
  }
  std::cout << "native-register-read-provenance-test: OK\n";
  return 0;
}
