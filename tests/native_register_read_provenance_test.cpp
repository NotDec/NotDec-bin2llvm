#include "notdec-bin2llvm/passes/register/RegisterReadProvenance.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

llvm::GlobalVariable *createRegisterGlobalWithUnit(llvm::Module &module,
                                                   llvm::StringRef name,
                                                   llvm::StringRef unit) {
  llvm::LLVMContext &context = module.getContext();
  auto *global = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, name);
  const std::string metadata = ("name=" + unit).str();
  global->setMetadata(
      "notdec.register",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, metadata)}));
  return global;
}

llvm::GlobalVariable *createRegisterGlobal(llvm::Module &module,
                                           llvm::StringRef name) {
  return createRegisterGlobalWithUnit(module, name, "RAX");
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

size_t countOccurrences(const std::string &text, const std::string &needle) {
  size_t count = 0;
  size_t position = 0;
  while ((position = text.find(needle, position)) != std::string::npos) {
    ++count;
    position += needle.size();
  }
  return count;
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

// Loop/SCC: 同一读经循环 PHI 同时以 ArgFlow（直接实参）和
// StoreBeforeCall（store 后紧跟同一调用）命中同一调用；ArgFlow 优先，
// 且同一读经循环/多路径只计 1 次。
bool testLoopSccArgFlowBeatsStoreBeforeCall() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-loop-scc-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *fmt = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *fn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "loop_fn", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", fn);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", fn);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", fn);
  llvm::IRBuilder<> entryBuilder(entry);
  llvm::LoadInst *read =
      createEntryRead(module, rax, entryBuilder, "loop_read");
  llvm::AllocaInst *slot =
      entryBuilder.CreateAlloca(i64, nullptr, "loop_slot");
  entryBuilder.CreateBr(loop);
  llvm::IRBuilder<> loopBuilder(loop);
  llvm::PHINode *phi = loopBuilder.CreatePHI(i64, 2, "loop_phi");
  phi->addIncoming(read, entry);
  llvm::Value *next =
      loopBuilder.CreateAdd(phi, loopBuilder.getInt64(1), "loop_next");
  phi->addIncoming(next, loop);
  loopBuilder.CreateStore(phi, slot);
  loopBuilder.CreateCall(fmt, {loopBuilder.getInt64(0), phi});
  loopBuilder.CreateCondBr(
      loopBuilder.CreateICmpEQ(next, loopBuilder.getInt64(10)), loop, exit);
  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRet(exitBuilder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  const std::string expected =
      "    variadic_callsite caller=loop_fn block=loop callee=__fprintf_chk "
      "occurrence=0 reads=1 func_occurrence=0 causal=arg_flow\n";
  if (text.find(expected) == std::string::npos ||
      countOccurrences(text, "variadic_callsite ") != 1) {
    std::cerr << "loop SCC arg_flow hint mismatch:\n" << text << "\n";
    return false;
  }
  return true;
}

// Diamond 多路径：同一读从 left/right 两条路径汇合到 merge，再流向同一
// CallBase，每条读对该调用只计 1 次。
bool testMultiPathSameReadCountedOnce() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-multipath-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *fmt = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *fn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "multi_fn", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", fn);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", fn);
  llvm::BasicBlock *right = llvm::BasicBlock::Create(context, "right", fn);
  llvm::BasicBlock *merge = llvm::BasicBlock::Create(context, "merge", fn);
  llvm::IRBuilder<> entryBuilder(entry);
  llvm::LoadInst *read =
      createEntryRead(module, rax, entryBuilder, "multi_read");
  entryBuilder.CreateCondBr(
      entryBuilder.CreateICmpEQ(read, entryBuilder.getInt64(0)), left, right);
  llvm::IRBuilder<> leftBuilder(left);
  llvm::Value *leftValue =
      leftBuilder.CreateAdd(read, leftBuilder.getInt64(1), "left_value");
  leftBuilder.CreateBr(merge);
  llvm::IRBuilder<> rightBuilder(right);
  llvm::Value *rightValue =
      rightBuilder.CreateAdd(read, rightBuilder.getInt64(2), "right_value");
  rightBuilder.CreateBr(merge);
  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *phi = mergeBuilder.CreatePHI(i64, 2, "merge_phi");
  phi->addIncoming(leftValue, left);
  phi->addIncoming(rightValue, right);
  mergeBuilder.CreateCall(fmt, {mergeBuilder.getInt64(0), phi});
  mergeBuilder.CreateRet(mergeBuilder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  const std::string expected =
      "    variadic_callsite caller=multi_fn block=merge callee=__fprintf_chk "
      "occurrence=0 reads=1 func_occurrence=0 causal=arg_flow\n";
  if (text.find(expected) == std::string::npos ||
      countOccurrences(text, "variadic_callsite ") != 1) {
    std::cerr << "multi-path hint mismatch:\n" << text << "\n";
    return false;
  }
  return true;
}

// HasArgFlow OR 聚合：两条读命中同一调用，一条 ArgFlow、一条
// StoreBeforeCall；reads 累加为 2，causal 由 HasArgFlow OR 得到 arg_flow。
bool testHasArgFlowOrAggregation() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-hasargflow-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *fmt = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *fn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "or_fn", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", fn));
  llvm::LoadInst *argRead =
      createEntryRead(module, rax, builder, "or_arg_read");
  llvm::LoadInst *storeRead =
      createEntryRead(module, rax, builder, "or_store_read");
  llvm::AllocaInst *slot = builder.CreateAlloca(i64, nullptr, "or_slot");
  builder.CreateStore(storeRead, slot);
  builder.CreateCall(fmt, {builder.getInt64(0), argRead});
  builder.CreateRet(builder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  const std::string expected =
      "    variadic_callsite caller=or_fn block=entry callee=__fprintf_chk "
      "occurrence=0 reads=2 func_occurrence=0 causal=arg_flow\n";
  if (text.find(expected) == std::string::npos ||
      countOccurrences(text, "variadic_callsite ") != 1) {
    std::cerr << "HasArgFlow OR aggregation hint mismatch:\n" << text << "\n";
    return false;
  }
  return true;
}

// 未知外部符号按符号级去重聚合：同一读到达同一符号多个调用点只计 1 次；
// 已知 libc 变参（__fprintf_chk）不输出 external_prototype；
// external_prototype 按 reads desc -> callsites desc -> callee 排序，调用点行按 reads desc 排序。
bool testExternalPrototypeAggregationAndOrdering() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-external-prototype-test",
                      context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *txInit = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64, i64}, false),
      llvm::GlobalValue::ExternalLinkage, "av_tx_init", module);
  llvm::Function *mallocFn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "av_malloc", module);
  llvm::Function *exprParse = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64, i64}, false),
      llvm::GlobalValue::ExternalLinkage, "av_expr_parse", module);
  llvm::Function *fmt = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *fn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "ext_proto_fn", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", fn));
  llvm::LoadInst *read1 =
      createEntryRead(module, rax, builder, "ext_read1");
  llvm::LoadInst *read2 =
      createEntryRead(module, rax, builder, "ext_read2");
  llvm::LoadInst *read3 =
      createEntryRead(module, rax, builder, "ext_read3");
  llvm::LoadInst *read4 =
      createEntryRead(module, rax, builder, "ext_read4");
  llvm::LoadInst *read5 =
      createEntryRead(module, rax, builder, "ext_read5");
  llvm::LoadInst *read6 =
      createEntryRead(module, rax, builder, "ext_read6");
  // av_tx_init：两个调用点；read1 命中两者，read2 仅命中第二个 ->
  // callsites=2, reads=2（read1 去重只计 1 次）。
  builder.CreateCall(txInit, {read1, builder.getInt64(0)});
  builder.CreateCall(txInit, {read1, read2});
  // av_malloc：一个调用点，read3 命中 -> callsites=1, reads=1。
  builder.CreateCall(mallocFn, {read3});
  // av_expr_parse：两个调用点均只被 read4 命中 -> callsites=2, reads=1。
  builder.CreateCall(exprParse, {read4, builder.getInt64(1)});
  builder.CreateCall(exprParse, {read4, builder.getInt64(2)});
  // 已知 libc 变参：两个调用点；read5 命中两者，read6 仅命中第二个 ->
  // 两个 variadic_callsite 行 reads 分别为 1 与 2，且不输出 external_prototype。
  builder.CreateCall(fmt, {builder.getInt64(0), read5});
  builder.CreateCall(fmt, {builder.getInt64(0), read5, read6});
  builder.CreateRet(builder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  const std::string txLine =
      "    external_prototype callee=av_tx_init callsites=2 reads=2 "
      "causal=arg_flow\n";
  const std::string exprLine =
      "    external_prototype callee=av_expr_parse callsites=2 reads=1 "
      "causal=arg_flow\n";
  const std::string mallocLine =
      "    external_prototype callee=av_malloc callsites=1 reads=1 "
      "causal=arg_flow\n";
  const std::string fprintfReads2 =
      "    variadic_callsite caller=ext_proto_fn block=entry "
      "callee=__fprintf_chk occurrence=1 reads=2 func_occurrence=1 "
      "causal=arg_flow\n";
  const std::string fprintfReads1 =
      "    variadic_callsite caller=ext_proto_fn block=entry "
      "callee=__fprintf_chk occurrence=0 reads=1 func_occurrence=0 "
      "causal=arg_flow\n";
  if (text.find(txLine) == std::string::npos ||
      text.find(exprLine) == std::string::npos ||
      text.find(mallocLine) == std::string::npos ||
      text.find(fprintfReads2) == std::string::npos ||
      text.find(fprintfReads1) == std::string::npos) {
    std::cerr << "external prototype lines missing:\n" << text << "\n";
    return false;
  }
  if (text.find("external_prototype callee=__fprintf_chk") !=
      std::string::npos) {
    std::cerr << "known libc variadic emitted external_prototype:\n"
              << text << "\n";
    return false;
  }
  const size_t txPos = text.find(txLine);
  const size_t exprPos = text.find(exprLine);
  const size_t mallocPos = text.find(mallocLine);
  const size_t fprintf2Pos = text.find(fprintfReads2);
  const size_t fprintf1Pos = text.find(fprintfReads1);
  if (!(txPos < exprPos && exprPos < mallocPos && mallocPos < fprintf2Pos &&
        fprintf2Pos < fprintf1Pos)) {
    std::cerr << "external prototype / callsite ordering mismatch:\n"
              << text << "\n";
    return false;
  }
  return true;
}

// lift/改写内部伪符号（notdec_native_* / notdec_pcode_*）的声明即使未折叠，
// 也不得作为未知外部原型或变参调用点候选输出，避免误导 Agent 注入原型。
bool testInternalPseudoSymbolDeclarationsExcludedFromHints() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-pseudo-symbol-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *native = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "notdec_native_4dbfd", module);
  llvm::Function *pcode = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, true),
      llvm::GlobalValue::ExternalLinkage, "notdec_pcode_foo", module);
  llvm::Function *fn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "pseudo_symbol_caller", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", fn));
  llvm::LoadInst *read1 =
      createEntryRead(module, rax, builder, "pseudo_read1");
  llvm::LoadInst *read2 =
      createEntryRead(module, rax, builder, "pseudo_read2");
  builder.CreateCall(native, {read1});
  builder.CreateCall(pcode, {read2});
  builder.CreateRet(builder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  if (text.find("external_prototype") != std::string::npos ||
      text.find("variadic_callsite") != std::string::npos) {
    std::cerr << "internal pseudo symbol emitted semantic hint:\n"
              << text << "\n";
    return false;
  }
  return true;
}

// 同一未知外部符号跨两个 caller 聚合：arg_flow 与 store_before_call 合并后
// callsites=2、reads=2，causal 取 arg_flow。
bool testUnknownExternalSymbolCrossCallerAggregation() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-cross-caller-test", context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *oracle = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "av_widget_init", module);
  llvm::Function *mid = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "agg_read_mid", module);
  llvm::IRBuilder<> midBuilder(
      llvm::BasicBlock::Create(context, "entry", mid));
  llvm::LoadInst *midRead =
      createEntryRead(module, rax, midBuilder, "agg_mid_read");
  midBuilder.CreateRet(midRead);

  llvm::Function *callerA = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "agg_caller_a", module);
  llvm::IRBuilder<> builderA(
      llvm::BasicBlock::Create(context, "entry", callerA));
  llvm::LoadInst *readA =
      createEntryRead(module, rax, builderA, "agg_caller_a_read");
  builderA.CreateCall(oracle, {readA});
  builderA.CreateRet(builderA.getInt64(0));

  llvm::Function *callerB = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "agg_caller_b", module);
  llvm::IRBuilder<> builderB(
      llvm::BasicBlock::Create(context, "entry", callerB));
  llvm::CallInst *midCall = builderB.CreateCall(mid, {});
  llvm::AllocaInst *slot =
      builderB.CreateAlloca(i64, nullptr, "agg_slot");
  builderB.CreateStore(midCall, slot);
  builderB.CreateCall(oracle, {builderB.getInt64(0)});
  builderB.CreateRet(builderB.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  const std::string expected =
      "    external_prototype callee=av_widget_init callsites=2 reads=2 "
      "causal=arg_flow\n";
  if (text.find(expected) == std::string::npos) {
    std::cerr << "cross-caller external_prototype aggregation missing:\n"
              << text << "\n";
    return false;
  }
  return true;
}

// K > 8192 时默认走 generation-stamped 回退路径；用测试专用阈值覆盖强制
// 同一模块走位图路径，二者输出必须逐字节一致。
bool testLargeCandidateSetFallbackMatchesBitmap() {
  constexpr unsigned CallCount = 8193;
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-large-candidates-test",
                      context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *fmt = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *txInit = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64, i64}, false),
      llvm::GlobalValue::ExternalLinkage, "av_tx_init", module);
  llvm::Function *fn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "many_fn", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", fn));
  llvm::LoadInst *read =
      createEntryRead(module, rax, builder, "many_read");
  for (unsigned i = 0; i < CallCount; ++i) {
    builder.CreateCall(fmt, {builder.getInt64(0), read});
  }
  // 同一读命中未知外部符号两个调用点：符号级去重后 callsites=2, reads=1。
  builder.CreateCall(txInit, {builder.getInt64(0), read});
  builder.CreateCall(txInit, {builder.getInt64(0), read});
  builder.CreateRet(builder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  unsetenv("NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT");
  std::string fallbackText;
  llvm::raw_string_ostream fallbackStream(fallbackText);
  analysis.print(fallbackStream);
  setenv("NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT", "1000000", 1);
  std::string bitmapText;
  llvm::raw_string_ostream bitmapStream(bitmapText);
  analysis.print(bitmapStream);
  unsetenv("NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT");

  const std::string expectedLast =
      "    variadic_callsite caller=many_fn block=entry callee=__fprintf_chk "
      "occurrence=8192 reads=1 func_occurrence=8192 causal=arg_flow\n";
  const std::string expectedExternal =
      "    external_prototype callee=av_tx_init callsites=2 reads=1 "
      "causal=arg_flow\n";
  if (fallbackText != bitmapText ||
      fallbackText.find(expectedLast) == std::string::npos ||
      countOccurrences(fallbackText, expectedExternal) != 1 ||
      countOccurrences(fallbackText, "variadic_callsite ") != CallCount + 2) {
    std::cerr << "large candidate fallback/bitmap mismatch: fallback_len="
              << fallbackText.size() << " bitmap_len=" << bitmapText.size()
              << " lines="
              << countOccurrences(fallbackText, "variadic_callsite ") << "\n";
    return false;
  }
  return true;
}

// abi_return_root 聚合：内部 callee 的 RAX/RDX 读汇聚到导出根函数
// root_many（RAX 经 PHI 多路径仍只计 1 次），root_one 直接返回 RAX 读；
// 按 reads 降序输出，位于 external_prototype 之后、调用点行之前；
// 有直接调用者的内部 callee 不得输出为 abi_return_root。
bool testAbiReturnRootAggregationAndOrdering() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-abi-return-root-test",
                      context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx =
      createRegisterGlobalWithUnit(module, "RDX", "RDX");

  llvm::Function *calleeRax = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "callee_rax", module);
  llvm::IRBuilder<> calleeRaxBuilder(
      llvm::BasicBlock::Create(context, "entry", calleeRax));
  llvm::LoadInst *raxRead =
      createEntryRead(module, rax, calleeRaxBuilder, "rax_read");
  calleeRaxBuilder.CreateRet(raxRead);

  llvm::Function *calleeRdx = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "callee_rdx", module);
  llvm::IRBuilder<> calleeRdxBuilder(
      llvm::BasicBlock::Create(context, "entry", calleeRdx));
  llvm::LoadInst *rdxRead =
      createEntryRead(module, rdx, calleeRdxBuilder, "rdx_read");
  calleeRdxBuilder.CreateRet(rdxRead);

  llvm::Function *rootMany = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "root_many", module);
  llvm::BasicBlock *rootEntry =
      llvm::BasicBlock::Create(context, "entry", rootMany);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", rootMany);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", rootMany);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", rootMany);
  llvm::IRBuilder<> rootBuilder(rootEntry);
  llvm::CallInst *raxCall =
      rootBuilder.CreateCall(calleeRax, {}, "rax_call");
  rootBuilder.CreateCondBr(
      rootBuilder.CreateICmpEQ(raxCall, rootBuilder.getInt64(0)), left,
      right);
  llvm::IRBuilder<> leftBuilder(left);
  llvm::Value *leftValue =
      leftBuilder.CreateAdd(raxCall, leftBuilder.getInt64(1), "left_value");
  leftBuilder.CreateBr(merge);
  llvm::IRBuilder<> rightBuilder(right);
  llvm::Value *rightValue =
      rightBuilder.CreateAdd(raxCall, rightBuilder.getInt64(2), "right_value");
  rightBuilder.CreateBr(merge);
  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *phi = mergeBuilder.CreatePHI(i64, 2, "merge_phi");
  phi->addIncoming(leftValue, left);
  phi->addIncoming(rightValue, right);
  llvm::CallInst *rdxCall =
      mergeBuilder.CreateCall(calleeRdx, {}, "rdx_call");
  llvm::Value *sum = mergeBuilder.CreateAdd(phi, rdxCall, "sum");
  mergeBuilder.CreateRet(sum);

  llvm::Function *rootOne = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "root_one", module);
  llvm::IRBuilder<> rootOneBuilder(
      llvm::BasicBlock::Create(context, "entry", rootOne));
  llvm::LoadInst *rootOneRead =
      createEntryRead(module, rax, rootOneBuilder, "root_one_read");
  rootOneBuilder.CreateRet(rootOneRead);

  llvm::Function *oracle = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "av_widget_init", module);
  llvm::Function *fmt = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *hintCaller = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "hint_caller", module);
  llvm::IRBuilder<> hintBuilder(
      llvm::BasicBlock::Create(context, "entry", hintCaller));
  llvm::LoadInst *extRead =
      createEntryRead(module, rax, hintBuilder, "ext_read");
  llvm::LoadInst *varRead =
      createEntryRead(module, rax, hintBuilder, "var_read");
  hintBuilder.CreateCall(oracle, {extRead});
  hintBuilder.CreateCall(fmt, {hintBuilder.getInt64(0), varRead});
  hintBuilder.CreateRet(hintBuilder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);

  const std::string externalLine =
      "    external_prototype callee=av_widget_init callsites=1 reads=1 "
      "causal=arg_flow\n";
  const std::string rootManyLine =
      "    abi_return_root function=root_many reads=2 units=RAX,RDX\n";
  const std::string rootOneLine =
      "    abi_return_root function=root_one reads=1 units=RAX\n";
  const std::string variadicLine =
      "    variadic_callsite caller=hint_caller block=entry "
      "callee=__fprintf_chk occurrence=0 reads=1 func_occurrence=0 "
      "causal=arg_flow\n";
  const size_t externalPos = text.find(externalLine);
  const size_t rootManyPos = text.find(rootManyLine);
  const size_t rootOnePos = text.find(rootOneLine);
  const size_t variadicPos = text.find(variadicLine);
  if (externalPos == std::string::npos ||
      rootManyPos == std::string::npos ||
      rootOnePos == std::string::npos ||
      variadicPos == std::string::npos ||
      !(externalPos < rootManyPos && rootManyPos < rootOnePos &&
        rootOnePos < variadicPos) ||
      countOccurrences(text, "abi_return_root ") != 2 ||
      text.find("abi_return_root function=callee_rax") != std::string::npos ||
      text.find("abi_return_root function=callee_rdx") != std::string::npos) {
    std::cerr << "abi_return_root aggregation/ordering mismatch:\n"
              << text << "\n";
    return false;
  }
  return true;
}

// 仅存在一个把寄存器读直接返回的无直接调用者根函数，模块中没有任何
// external/变参/间接调用，semantic override hints 仍须输出 abi_return_root。
bool testAbiReturnRootOnlyWithoutCallsiteHints() {
  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-abi-return-only-test",
                      context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::Function *root = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "only_root", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", root));
  llvm::LoadInst *read =
      createEntryRead(module, rax, builder, "only_read");
  builder.CreateRet(read);

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string text;
  llvm::raw_string_ostream stream(text);
  analysis.print(stream);
  const std::string expected =
      "    abi_return_root function=only_root reads=1 units=RAX\n";
  if (text.find("  semantic override hints:\n") == std::string::npos ||
      text.find(expected) == std::string::npos ||
      countOccurrences(text, "abi_return_root ") != 1 ||
      text.find("external_prototype") != std::string::npos ||
      text.find("variadic_callsite") != std::string::npos ||
      text.find("indirect_callsite") != std::string::npos) {
    std::cerr << "abi_return_root-only hint mismatch:\n" << text << "\n";
    return false;
  }
  return true;
}

// NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT=1 强制 abi_return_root
// 候选数超过阈值走 generation-stamped worklist 回退路径；与位图路径输出
// 必须逐字节一致，测试后恢复原环境变量。
bool testAbiReturnRootFallbackMatchesBitmap() {
  struct EnvVarGuard {
    std::string Name;
    bool HadValue = false;
    std::string Value;

    explicit EnvVarGuard(const char *name) : Name(name) {
      if (const char *value = std::getenv(name)) {
        HadValue = true;
        Value = value;
      }
    }
    ~EnvVarGuard() {
      if (HadValue) {
        setenv(Name.c_str(), Value.c_str(), 1);
      } else {
        unsetenv(Name.c_str());
      }
    }
  };

  llvm::LLVMContext context;
  llvm::Module module("register-read-provenance-abi-return-fallback-test",
                      context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx =
      createRegisterGlobalWithUnit(module, "RDX", "RDX");

  llvm::Function *mid = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::InternalLinkage, "fallback_mid", module);
  llvm::IRBuilder<> midBuilder(
      llvm::BasicBlock::Create(context, "entry", mid));
  llvm::LoadInst *midRead =
      createEntryRead(module, rax, midBuilder, "fallback_mid_read");
  midBuilder.CreateRet(midRead);

  llvm::Function *rootA = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "fallback_root_a", module);
  llvm::IRBuilder<> rootABuilder(
      llvm::BasicBlock::Create(context, "entry", rootA));
  llvm::CallInst *midCall =
      rootABuilder.CreateCall(mid, {}, "fallback_mid_call");
  rootABuilder.CreateRet(midCall);

  llvm::Function *rootB = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "fallback_root_b", module);
  llvm::IRBuilder<> rootBBuilder(
      llvm::BasicBlock::Create(context, "entry", rootB));
  llvm::LoadInst *rootBRead =
      createEntryRead(module, rdx, rootBBuilder, "fallback_root_b_read");
  rootBBuilder.CreateRet(rootBRead);

  llvm::Function *fmt = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, true),
      llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "fallback_caller", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  llvm::LoadInst *callerRead =
      createEntryRead(module, rax, callerBuilder, "fallback_caller_read");
  callerBuilder.CreateCall(fmt,
                           {callerBuilder.getInt64(0), callerRead});
  callerBuilder.CreateRet(callerBuilder.getInt64(0));

  notdec::bin2llvm::RegisterReadProvenanceAnalysis analysis(module);
  std::string fallbackText;
  std::string bitmapText;
  {
    EnvVarGuard guard("NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT");
    setenv("NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT", "1", 1);
    llvm::raw_string_ostream fallbackStream(fallbackText);
    analysis.print(fallbackStream);
    setenv("NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT", "1000000", 1);
    llvm::raw_string_ostream bitmapStream(bitmapText);
    analysis.print(bitmapStream);
  }

  const std::string rootALine =
      "    abi_return_root function=fallback_root_a reads=1 units=RAX\n";
  const std::string rootBLine =
      "    abi_return_root function=fallback_root_b reads=1 units=RDX\n";
  const std::string variadicLine =
      "    variadic_callsite caller=fallback_caller block=entry "
      "callee=__fprintf_chk occurrence=0 reads=1 func_occurrence=0 "
      "causal=arg_flow\n";
  if (fallbackText != bitmapText ||
      fallbackText.find(rootALine) == std::string::npos ||
      fallbackText.find(rootBLine) == std::string::npos ||
      fallbackText.find(variadicLine) == std::string::npos) {
    std::cerr << "abi_return_root fallback/bitmap mismatch: fallback_len="
              << fallbackText.size() << " bitmap_len=" << bitmapText.size()
              << "\nfallback:\n"
              << fallbackText << "\nbitmap:\n"
              << bitmapText << "\n";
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
  if (!testCausalStoreBeforeCallHint() || !testControlOnlyReadNoHint() ||
      !testLoopSccArgFlowBeatsStoreBeforeCall() ||
      !testMultiPathSameReadCountedOnce() || !testHasArgFlowOrAggregation() ||
      !testExternalPrototypeAggregationAndOrdering() ||
      !testInternalPseudoSymbolDeclarationsExcludedFromHints() ||
      !testUnknownExternalSymbolCrossCallerAggregation() ||
      !testLargeCandidateSetFallbackMatchesBitmap() ||
      !testAbiReturnRootAggregationAndOrdering() ||
      !testAbiReturnRootOnlyWithoutCallsiteHints() ||
      !testAbiReturnRootFallbackMatchesBitmap()) {
    return 1;
  }
  std::cout << "native-register-read-provenance-test: OK\n";
  return 0;
}
