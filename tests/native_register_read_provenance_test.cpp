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
  std::cout << "native-register-read-provenance-test: OK\n";
  return 0;
}
