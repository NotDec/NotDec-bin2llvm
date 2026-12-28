#include "RegisterTestHarness.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/NoFolder.h"

namespace {

llvm::MDNode *summaryPhiMetadataWithOffset(llvm::LLVMContext &context,
                                           const std::string &name,
                                           uint64_t bitOffset) {
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "name=" + name),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
          llvm::Type::getInt64Ty(context), bitOffset)),
  };
  return llvm::MDNode::get(context, fields);
}

bool isPtrToIntConstantOf(llvm::Value *value, llvm::Constant *pointer,
                          llvm::Type *intType) {
  auto *expr = llvm::dyn_cast_or_null<llvm::ConstantExpr>(value);
  return expr != nullptr &&
         expr->getOpcode() == llvm::Instruction::PtrToInt &&
         expr->getType() == intType && expr->getOperand(0) == pointer;
}

bool testDeadFlagStoreBeforeCallIsRemoved() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-dead-flag-before-call", context);
  attachTestAbi(module);
  llvm::GlobalVariable *of = createRegisterGlobal(
      module, "OF", llvm::Type::getInt8Ty(context), 523, 1);

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "external_callee", module);

  llvm::Function *function =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "dead_flag_store_before_call", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, of, llvm::ConstantInt::get(of->getValueType(), 1),
                "OF");
  builder.CreateCall(calleeType, callee);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  function = module.getFunction("dead_flag_store_before_call");
  return expect(function != nullptr, "dead flag store function missing") &&
         expect(countStoresTo(*function, of) == 0,
                "dead flag store before call was not removed") &&
         verifyOk(module, "module failed verifier after dead flag store test");
}

bool testPostRewriteInstCombineExposesDeadFlagStore() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-post-rewrite-instcombine", context);
  attachTestAbi(module);
  llvm::GlobalVariable *of = createRegisterGlobal(
      module, "OF", llvm::Type::getInt8Ty(context), 523, 1);

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee =
      llvm::Function::Create(calleeType, llvm::GlobalValue::ExternalLinkage,
                             "external_callee", module);
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getInt8Ty(context), {});
  llvm::Function *function =
      llvm::Function::Create(functionType, llvm::GlobalValue::ExternalLinkage,
                             "post_instcombine_flag_store", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, of, llvm::ConstantInt::get(of->getValueType(), 1),
                "OF");
  builder.CreateCall(calleeType, callee);
  llvm::LoadInst *loaded = loadRegister(builder, of, "OF", "of.after");
  llvm::Value *deadUse =
      builder.CreateSelect(llvm::ConstantInt::getFalse(context), loaded,
                           llvm::ConstantInt::get(of->getValueType(), 0));
  builder.CreateRet(deadUse);

  runThreePhaseRegisterElimination(module);
  function = module.getFunction("post_instcombine_flag_store");
  unsigned ofStores = 0;
  if (function != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store != nullptr &&
          store->getPointerOperand()->stripPointerCasts() == of) {
        ++ofStores;
      }
    }
  }
  return expect(function != nullptr, "post-rewrite flag function missing") &&
         expect(ofStores == 0, "dead OF store remained after cleanup loop") &&
         verifyOk(module,
                  "module failed verifier after post-rewrite cleanup test");
}

bool testPartialEntryMaskDoesNotCreateNarrowParam() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-partial-entry-param", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  (void)createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_entry_sink");
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, r8->getType(), i8Type, 64, 8);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, r8->getType(), i32Type, 64, 32);

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                       {llvm::Type::getInt1Ty(context)}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "partial_entry_param", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  // 先无条件写低字节，再读 32 位：入口值只剩 bit 8..32 可能还活着，
  // MayUseEntryMask = 0xFFFFFF00（真正的"部分入口读"）。
  builder.CreateCall(partialWrite, {r8, llvm::ConstantInt::get(i8Type, 7),
                                    llvm::ConstantInt::get(i64Type, 0)});
  llvm::Value *value =
      builder.CreateCall(partialRead, {r8, llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateStore(value, sink);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten = module.getFunction("partial_entry_param");
  bool hasR8Param = false;
  if (rewritten != nullptr) {
    for (const llvm::Argument &arg : rewritten->args()) {
      hasR8Param |= arg.getName().starts_with("R8");
    }
  }
  return expect(rewritten != nullptr, "partial entry param function missing") &&
         expect(!hasR8Param,
                "partial-entry R8 read created a narrow parameter") &&
         verifyOk(module,
                  "module failed verifier after partial entry param test");
}

bool testInternalSignatureRewriteUsesNarrowEntryRangeArg() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-narrow-entry-range-arg", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rdi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *function =
      llvm::Function::Create(voidType, llvm::GlobalValue::ExternalLinkage,
                             "notdec_native_read_entry_rdi32", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *input = builder.CreateCall(
      partialRead,
      {rdi, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "input32");
  builder.CreateStore(input, sink);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten =
      module.getFunction("notdec_native_read_entry_rdi32");

  return expect(rewritten != nullptr, "narrow RDI entry callee missing") &&
         expect(rewritten->arg_size() == 1,
                "narrow RDI entry was not added as argument") &&
         expect(rewritten->getArg(0)->getType()->isIntegerTy(32),
                "narrow RDI entry argument was not i32") &&
         expect(!hasRegisterLoad(*rewritten, "RDI"),
                "narrow RDI entry left raw RDI load") &&
         expect(!hasPartialReadCall(*rewritten),
                "narrow RDI entry left partial read helper") &&
         verifyOk(
             module,
             "module failed verifier after narrow RDI entry argument test");
}

bool testNarrowEntryRangeDoesNotCreateWholeEntryLoad() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-narrow-entry-range-no-full-load", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rdi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *function =
      llvm::Function::Create(voidType, llvm::GlobalValue::ExternalLinkage,
                             "notdec_native_entry_rdi32_no_full_load", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *input = builder.CreateCall(
      partialRead,
      {rdi, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "input32");
  builder.CreateStore(input, sink);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten =
      module.getFunction("notdec_native_entry_rdi32_no_full_load");

  return expect(rewritten != nullptr,
                "narrow entry range callee missing after rewrite") &&
         expect(rewritten->arg_size() == 1 &&
                    rewritten->getArg(0)->getType()->isIntegerTy(32),
                "narrow entry range did not create one i32 entry argument") &&
         expect(!hasRegisterLoad(*rewritten, "RDI"),
                "narrow entry range created whole RDI entry load") &&
         expect(!hasPartialReadCall(*rewritten),
                "narrow entry range left partial read helper") &&
         verifyOk(module,
                  "module failed verifier after narrow entry range input test");
}



bool testZeroExtensionMaterializationCollapsed() {
  llvm::LLVMContext context;
  llvm::Module module("zero-extension-materialization", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *source = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "materialize_source");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i32Type, 64, 32);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i32Type, 64, 32);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "zero_extension_materialization",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateTrunc(
      builder.CreateLoad(i64Type, source, "source"), i32Type, "value32");
  builder.CreateCall(partialWrite,
                     {rax, value, llvm::ConstantInt::get(i64Type, 0)});
  llvm::Value *read = builder.CreateCall(
      partialRead, {rax, llvm::ConstantInt::get(i64Type, 0)}, "read32");
  builder.CreateStore(builder.CreateZExt(read, i64Type), rax);
  builder.CreateRetVoid();

  auto summary =
      notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module, true);
  llvm::Function *rewritten =
      module.getFunction("zero_extension_materialization");
  llvm::StoreInst *store = nullptr;
  if (rewritten != nullptr) {
    for (llvm::BasicBlock &block : *rewritten) {
      for (llvm::Instruction &inst : block) {
        auto *candidate = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (candidate != nullptr &&
            candidate->getPointerOperand()->stripPointerCasts() == rax) {
          store = candidate;
        }
      }
    }
  }
  bool storedZeofValue = false;
  if (store != nullptr) {
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(store->getValueOperand())) {
      storedZeofValue = zext->getOperand(0) == value;
    }
  }
  return expect(summary.ZeroExtensionCollapsed == 1,
                "zero extension materialization was not collapsed") &&
         expect(rewritten != nullptr,
                "zero extension materialization function disappeared") &&
         expect(!hasPartialWriteCall(*rewritten),
                "collapsed function kept the partial write") &&
         expect(!hasPartialReadCall(*rewritten),
                "collapsed function kept the back read") &&
         expect(store != nullptr,
                "collapsed function lost the full register store") &&
         expect(storedZeofValue,
                "collapsed store does not zero-extend the written value") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after zero extension collapse test");
}

bool testZeroExtensionMaterializationRequiresAdjacency() {
  llvm::LLVMContext context;
  llvm::Module module("zero-extension-materialization-not-adjacent", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *source = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "materialize_source");
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i32Type, 64, 32);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i32Type, 64, 32);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::InternalLinkage, "zero_extension_not_adjacent",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateTrunc(
      builder.CreateLoad(i64Type, source, "source"), i32Type, "value32");
  builder.CreateCall(partialWrite,
                     {rax, value, llvm::ConstantInt::get(i64Type, 0)});
  // 中间插一条对同一寄存器的整寄存器 load：写和回读不再相邻，折叠不安全。
  (void)builder.CreateLoad(i64Type, rax, "sneak");
  llvm::Value *read = builder.CreateCall(
      partialRead, {rax, llvm::ConstantInt::get(i64Type, 0)}, "read32");
  builder.CreateStore(builder.CreateZExt(read, i64Type), rax);
  builder.CreateRetVoid();

  auto summary =
      notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module, true);
  return expect(summary.ZeroExtensionCollapsed == 0,
                "non-adjacent zero extension materialization was collapsed") &&
         expect(!llvm::verifyModule(module, &llvm::errs()),
                "module failed verifier after non-adjacent materialization");
}

bool testBranchPartialReadUsesNarrowRangePhi() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-partial-read-range-phi", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "condition");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "branch_partial_read_range_phi", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  builder.CreateCondBr(cond, left, right);

  builder.SetInsertPoint(left);
  builder.CreateCall(
      partialWrite,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 7),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  builder.CreateCall(
      partialWrite,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 11),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *after = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)},
      "after_partial");
  builder.CreateStore(after, sink);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  llvm::Function *rewritten =
      module.getFunction("branch_partial_read_range_phi");
  unsigned i32Merge = 0;
  unsigned i64Phis = 0;
  if (rewritten != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
      if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
        if (phi->getType()->isIntegerTy(32)) {
          ++i32Merge;
        }
        if (phi->getType()->isIntegerTy(64)) {
          ++i64Phis;
        }
      } else if (auto *sel = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
        if (sel->getType()->isIntegerTy(32)) {
          ++i32Merge;
        }
      }
    }
  }

  return expect(rewritten != nullptr, "branch partial read function missing") &&
         expect(countPartialReadCalls(*rewritten, rax, 32, 32) == 0,
                "branch partial read helper call remained") &&
         expect(i32Merge >= 1,
                "branch partial read did not create a narrow i32 phi/select") &&
         expect(i64Phis == 0,
                "branch partial read created a whole-register i64 phi") &&
         verifyOk(module, "module failed verifier after branch range phi test");
}

bool testBranchFullLoadAfterPartialWriteUsesNarrowRangePhi() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-full-load-range-phi", context);
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_ssa_no_return_test";
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "condition");
  auto *sink = new llvm::GlobalVariable(module, rax->getValueType(), false,
                                        llvm::GlobalValue::ExternalLinkage,
                                        nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "branch_full_load_range_phi", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left = llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  builder.CreateCondBr(cond, left, right);

  builder.SetInsertPoint(left);
  builder.CreateCall(
      partialWrite,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 7),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  builder.CreateCall(
      partialWrite,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 11),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::LoadInst *after = loadRegister(builder, rax, "RAX", "after_partial");
  builder.CreateStore(after, sink);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  function = module.getFunction("branch_full_load_range_phi");
  if (function == nullptr) {
    return expect(false, "branch full load function missing after rewrite");
  }
  unsigned i64Phis = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
    if (phi == nullptr) {
      continue;
    }
    if (phi->getType()->isIntegerTy(64)) {
      ++i64Phis;
    }
  }

  return expect(!hasRegisterLoad(*function, "RAX"),
                "branch full load left raw RAX load") &&
         expect(!hasPartialWriteCall(*function),
                "branch full load left partial write helper") &&
         expect(i64Phis == 0,
                "branch full load created a whole-register i64 phi") &&
         verifyOk(
             module,
             "module failed verifier after branch full-load range phi test");
}

bool testLoopPartialWriteUsesNarrowRangePhi() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-loop-partial-write-range-phi", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "condition");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "loop_partial_write_range_phi", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *body = llvm::BasicBlock::Create(context, "body", function);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", function);

  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);

  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(
      partialWrite,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  builder.CreateCondBr(cond, body, exit);

  builder.SetInsertPoint(body);
  llvm::Value *current = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)},
      "current");
  llvm::Value *next = builder.CreateAdd(
      current, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 1),
      "next");
  builder.CreateCall(
      partialWrite,
      {rax, next, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  builder.CreateBr(header);

  builder.SetInsertPoint(exit);
  llvm::Value *after = builder.CreateCall(
      partialRead,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)},
      "after");
  builder.CreateStore(after, sink);
  builder.CreateRetVoid();

  runThreePhaseRegisterElimination(module);
  function = module.getFunction("loop_partial_write_range_phi");
  if (function == nullptr) {
    return expect(false, "loop partial write function missing after rewrite");
  }
  unsigned i32Phis = 0;
  unsigned i64Phis = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
    if (phi == nullptr) {
      continue;
    }
    if (phi->getType()->isIntegerTy(32)) {
      ++i32Phis;
    }
    if (phi->getType()->isIntegerTy(64)) {
      ++i64Phis;
    }
  }

  return expect(countPartialReadCalls(*function, rax, 32, 32) == 0,
                "loop partial read helper call remained") &&
         expect(!hasPartialWriteCall(*function),
                "loop partial write helper call remained") &&
         expect(i32Phis >= 1, "loop partial write did not create i32 phi") &&
         expect(i64Phis == 0,
                "loop partial write created a whole-register i64 phi") &&
         verifyOk(module, "module failed verifier after loop range phi test");
}

bool testLowBitPeepholeRewritesFullLoadTrunc() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-low-bit-peephole-trunc", context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "low_bit_trunc", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *full = loadRegister(builder, rsi, "RSI", "full_rsi");
  llvm::Value *low =
      builder.CreateTrunc(full, llvm::Type::getInt32Ty(context), "low_rsi");
  builder.CreateStore(low, sink);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);

  return expect(summary.Rewrites == 1,
                "low-bit peephole did not rewrite full load trunc") &&
         expect(summary.DirectTruncRewrites == 1,
                "low-bit peephole did not count direct trunc rewrite") &&
         expect(!hasRegisterLoad(*function, "RSI"),
                "low-bit peephole left full RSI load") &&
         expect(countPartialReadCalls(*function, rsi, 0, 32) == 1,
                "low-bit peephole did not create low32 partial read") &&
         verifyOk(module, "module failed verifier after low-bit trunc test");
}

bool testLowBitPeepholeRewritesShiftTrunc() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-low-bit-peephole-shift-trunc", context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "low_bit_shift_trunc", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *full = loadRegister(builder, rsi, "RSI", "full_rsi");
  llvm::Value *shifted = builder.CreateLShr(
      full, llvm::ConstantInt::get(rsi->getValueType(), 32), "high_shift");
  llvm::Value *high =
      builder.CreateTrunc(shifted, llvm::Type::getInt32Ty(context), "high_rsi");
  builder.CreateStore(high, sink);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);

  return expect(summary.Rewrites == 1,
                "low-bit peephole did not rewrite shift trunc") &&
         expect(summary.ShiftTruncRewrites == 1,
                "low-bit peephole did not count shift trunc rewrite") &&
         expect(!hasRegisterLoad(*function, "RSI"),
                "low-bit peephole left shifted full RSI load") &&
         expect(countPartialReadCalls(*function, rsi, 32, 32) == 1,
                "low-bit peephole did not create high32 partial read") &&
         verifyOk(module,
                  "module failed verifier after low-bit shift trunc test");
}

bool testLowBitPeepholeSkipsMultiUseFullLoad() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-low-bit-peephole-multi-use", context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *narrowSink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "narrow_sink");
  auto *fullSink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "full_sink");

  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "low_bit_multi_use", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *full = loadRegister(builder, rsi, "RSI", "full_rsi");
  llvm::Value *low =
      builder.CreateTrunc(full, llvm::Type::getInt32Ty(context), "low_rsi");
  builder.CreateStore(low, narrowSink);
  builder.CreateStore(full, fullSink);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);

  return expect(summary.Rewrites == 0,
                "low-bit peephole rewrote a multi-use full load") &&
         expect(summary.MultiUseLoadsSkipped == 1,
                "low-bit peephole did not count multi-use skip") &&
         expect(hasRegisterLoad(*function, "RSI"),
                "low-bit peephole removed full load with live full use") &&
         expect(!hasPartialReadCall(*function),
                "low-bit peephole created partial read for multi-use load") &&
         verifyOk(module,
                  "module failed verifier after low-bit multi-use test");
}

bool testByteIndexPeepholeNarrowsByteOnlyWideRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-byte-index-narrow", context);
  llvm::Function *function =
      buildByteIndexFunction(module, "byte_index_narrow", ByteIndexShape::ByteOnly);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexCandidates >= 1,
                "byte index peephole did not see the index write") &&
         expect(summary.ByteIndexRewrites == 1,
                "byte index peephole did not narrow the wide read") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 0,
                "byte index peephole left the 32-bit source read") &&
         expect(countPartialReadCalls(*function, source, 0, 8) == 1,
                "byte index peephole did not create the 8-bit source read") &&
         verifyOk(module, "module failed verifier after byte index narrowing");
}

bool testByteIndexPeepholeSkipsWideReadInRegion() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-byte-index-wide-read", context);
  llvm::Function *function = buildByteIndexFunction(
      module, "byte_index_wide_read", ByteIndexShape::WideReadInRegion);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 0,
                "byte index peephole narrowed across a 32-bit read") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 1,
                "byte index peephole changed the source read on skip") &&
         verifyOk(module, "module failed verifier after byte index skip");
}

bool testByteIndexPeepholeSkipsRealCallInRegion() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-byte-index-call", context);
  llvm::Function *function = buildByteIndexFunction(
      module, "byte_index_call", ByteIndexShape::RealCallInRegion);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 0,
                "byte index peephole narrowed across a real call") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 1,
                "byte index peephole changed the source read on skip") &&
         verifyOk(module, "module failed verifier after byte index skip");
}

bool testByteIndexPeepholeSkipsWithoutByteRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-byte-index-no-read", context);
  llvm::Function *function = buildByteIndexFunction(
      module, "byte_index_no_read", ByteIndexShape::NoByteRead);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 0,
                "byte index peephole matched without any byte read") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 1,
                "byte index peephole changed the source read on skip") &&
         verifyOk(module, "module failed verifier after byte index skip");
}

bool testByteIndexPeepholeSkipsMultiUseWideRead() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-byte-index-multi-use", context);
  llvm::Function *function = buildByteIndexFunction(
      module, "byte_index_multi_use", ByteIndexShape::WideMultipleUses);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 0,
                "byte index peephole narrowed a multi-use wide read") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 1,
                "byte index peephole changed the source read on skip") &&
         verifyOk(module, "module failed verifier after byte index skip");
}

bool testWidthNarrowNarrowsRegisterMove() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-width-narrow-move-byte", context);
  llvm::Function *function = buildWidthNarrowFunction(
      module, "width_narrow_move_byte", WidthNarrowShape::MoveByte);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 1,
                "register move was not narrowed to the observed byte") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 0,
                "wide read of the moved register remained") &&
         expect(countPartialReadCalls(*function, source, 0, 8) == 1,
                "narrow byte read of the moved register missing") &&
         verifyOk(module, "module failed verifier after register move narrowing");
}

bool testWidthNarrowNarrowsToHalfWordObservation() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-width-narrow-half", context);
  llvm::Function *function = buildWidthNarrowFunction(
      module, "width_narrow_move_half", WidthNarrowShape::MoveHalf);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 1,
                "half word observation did not narrow the source read") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 0,
                "wide read remained after half word narrowing") &&
         expect(countPartialReadCalls(*function, source, 0, 16) == 1,
                "narrow half word read missing") &&
         verifyOk(module, "module failed verifier after half word narrowing");
}

bool testWidthNarrowHandlesConstantShift() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-width-narrow-shift", context);
  llvm::Function *function = buildWidthNarrowFunction(
      module, "width_narrow_shift_right", WidthNarrowShape::ShiftRight);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 1,
                "constant right shift did not narrow the source read") &&
         expect(countPartialReadCalls(*function, source, 0, 16) == 1,
                "right shift narrowing produced the wrong read width") &&
         verifyOk(module, "module failed verifier after shift narrowing");
}

bool testWidthNarrowSkipsDivision() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-width-narrow-division", context);
  llvm::Function *function = buildWidthNarrowFunction(
      module, "width_narrow_division", WidthNarrowShape::Division);
  llvm::GlobalVariable *source = module.getGlobalVariable("RSI");
  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.ByteIndexRewrites == 0,
                "division chain was narrowed although it is not low bit closed") &&
         expect(countPartialReadCalls(*function, source, 0, 32) == 1,
                "wide source read disappeared on a division chain") &&
         verifyOk(module, "module failed verifier after division skip");
}

bool testDeadFlagStorePeepholeRemovesDeadChain() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-dead-flag-store", context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *zf = new llvm::GlobalVariable(
      module, llvm::Type::getInt8Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "ZF");
  llvm::Function *read32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, rsi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "dead_flag_store", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateCall(
      read32, {rsi, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "value");
  llvm::Value *isZero = builder.CreateICmpEQ(
      value, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0));
  builder.CreateStore(builder.CreateZExt(isZero, llvm::Type::getInt8Ty(context)),
                      zf);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.DeadFlagStoresRemoved == 1,
                "dead flag store was not removed") &&
         expect(summary.DeadFlagValuesRemoved >= 4,
                "dead flag chain was not erased") &&
         expect(countPartialReadCalls(*function, rsi, 0, 32) == 0,
                "dead flag chain kept the register read") &&
         verifyOk(module, "module failed verifier after dead flag elimination");
}

bool testDeadFlagStorePeepholeKeepsReadFlag() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-live-flag-store", context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *zf = new llvm::GlobalVariable(
      module, llvm::Type::getInt8Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "ZF");
  llvm::Function *read32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, rsi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "live_flag_store", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *taken = llvm::BasicBlock::Create(context, "taken", function);
  llvm::BasicBlock *other = llvm::BasicBlock::Create(context, "other", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *value = builder.CreateCall(
      read32, {rsi, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)},
      "value");
  llvm::Value *isZero = builder.CreateICmpEQ(
      value, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0));
  builder.CreateStore(builder.CreateZExt(isZero, llvm::Type::getInt8Ty(context)),
                      zf);
  llvm::Value *flag = builder.CreateLoad(llvm::Type::getInt8Ty(context), zf);
  llvm::Value *flagIsZero = builder.CreateICmpEQ(
      flag, llvm::ConstantInt::get(llvm::Type::getInt8Ty(context), 0));
  builder.CreateCondBr(flagIsZero, taken, other);
  builder.SetInsertPoint(taken);
  builder.CreateRetVoid();
  builder.SetInsertPoint(other);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(summary.DeadFlagStoresRemoved == 0,
                "live flag store was removed") &&
         expect(countPartialReadCalls(*function, rsi, 0, 32) == 1,
                "live flag chain was erased") &&
         verifyOk(module, "module failed verifier after live flag check");
}

bool testPostRewritePeepholeSimplifiesExtractFromInsertedRange() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-post-rewrite-peephole-inserted-extract",
                      context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *type = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {llvm::Type::getInt32Ty(context)}, false);
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "final_cleanup_inserted_extract", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Argument *lowArg = function->getArg(0);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rbx->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *insert =
      notdec::bin2llvm::getOrInsertNativeRegisterValueInsert(
          module, llvm::Type::getInt64Ty(context),
          llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Value *high = builder.CreateCall(
      partialRead,
      {rbx, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  llvm::Value *full = builder.CreateCall(
      insert,
      {llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0), lowArg,
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0)});
  full = builder.CreateCall(
      insert, {full, high,
               llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  llvm::Value *lowAgain =
      builder.CreateTrunc(full, llvm::Type::getInt32Ty(context), "low_again");
  builder.CreateStore(lowAgain, sink);
  builder.CreateRetVoid();

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);
  auto cleanup = notdec::bin2llvm::runNativeRegisterFinalCleanup(module);

  bool storeUsesArg = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    storeUsesArg |= store != nullptr && store->getPointerOperand() == sink &&
                    store->getValueOperand() == lowArg;
  }

  return expect(peephole.ValueRangeExtractsSimplified == 1,
                "inserted range extract was not simplified") &&
         expect(storeUsesArg,
                "low range did not rewrite to the inserted value") &&
         expect(
             cleanup.DeadRegisterReadsRemoved == 1,
             "dead high partial read remained after extract simplification") &&
         expect(module.getGlobalVariable("RBX") == nullptr,
                "dead RBX global remained after inserted extract cleanup") &&
         expect(cleanup.RemainingRegisterAccesses == 0,
                "inserted extract cleanup left register residue") &&
         verifyOk(module,
                  "module failed verifier after inserted extract cleanup test");
}

bool testConstantDivisionMagicFold() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-constant-division-magic", context);
  const MagicDivisionCase cases[] = {
      {3, 0xAAAAAAAAAAAAAAABULL, 1},
      {5, 0xCCCCCCCCCCCCCCCDULL, 2},
      {6, 0xAAAAAAAAAAAAAAABULL, 2},
      {9, 0xE38E38E38E38E38FULL, 3},
      {10, 0xCCCCCCCCCCCCCCCDULL, 3},
      {72, 0xE38E38E38E38E38FULL, 6},
      // 除数没有上界，4097 也要认出来。
      {4097, 0xFFF000FFF000FFF1ULL, 12},
      // x/1000000000：clang 先 shrq $9 再对 1953125 用魔数，被除数范围收到
      // 55 位才成立（L 不收紧的话这个魔数验证不过）。
      {1953125, 19342813113834067ULL, 11, 9},
  };
  bool built = true;
  for (const MagicDivisionCase &testCase : cases) {
    std::string suffix = std::to_string(testCase.ExpectedDivisor);
    built &= buildMagicDivisionFunction(module, "div_" + suffix, testCase,
                                        /*foldCorrectionShift=*/false) !=
             nullptr;
    built &= buildMagicDivisionFunction(module, "folded_div_" + suffix,
                                        testCase,
                                        /*foldCorrectionShift=*/true) !=
             nullptr;
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = built;
  for (const MagicDivisionCase &testCase : cases) {
    std::string suffix = std::to_string(testCase.ExpectedDivisor);
    for (const std::string &name :
         {"div_" + suffix, "folded_div_" + suffix}) {
      llvm::Function *function = module.getFunction(name);
      allFolded &=
          expect(function != nullptr, "magic division function is missing") &&
          expect(functionHasUdivBy(*function, testCase.ExpectedDivisor),
                 "magic multiply chain was not folded back to udiv") &&
          expect(!functionHasMul(*function),
                 "magic multiply chain survived the udiv fold");
    }
  }

  return expect(peephole.ConstantDivisionsRecognized == 2 * std::size(cases),
                "unexpected number of recognized constant divisions") &&
         allFolded &&
         verifyOk(module, "module failed verifier after magic division fold");
}

bool testConstantDivisionUnknownMagicIsLeftAlone() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-constant-division-unknown-magic", context);
  // 不对应任何除数的魔数（既不是 ceil(2^K/d) 也过不了误差条件）：必须整体跳过，
  // 不能猜一个邻近的除数。
  const MagicDivisionCase testCase = {0, 1234567890123456789ULL, 3};
  llvm::Function *function =
      buildMagicDivisionFunction(module, "not_a_division", testCase,
                                 /*foldCorrectionShift=*/false);

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool sawUdiv = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    sawUdiv |= inst.getOpcode() == llvm::Instruction::UDiv;
  }

  return expect(peephole.ConstantDivisionsRecognized == 0,
                "non-division magic must not be recognized") &&
         expect(functionHasMul(*function),
                "non-division magic lost its multiply") &&
         expect(!sawUdiv, "non-division magic was folded to a udiv") &&
         verifyOk(module, "module failed verifier after unknown magic skip");
}

bool testConstantDivisionMagicFoldI386() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-constant-division-magic-i386", context);
  const MagicDivisionCase cases[] = {
      {3, 0xAAAAAAABULL, 1},
      {5, 0xCCCCCCCDULL, 2},
      {6, 0xAAAAAAABULL, 2},
      {9, 0x38E38E39ULL, 1},
      {10, 0xCCCCCCCDULL, 3},
      {100, 0x51EB851FULL, 5},
      {1000, 0x10624DD3ULL, 6},
      // x/10^9：clang -m32 先 shrl $9 再对 1953125 用 M = 0x44B83、s = 7。
      {1953125, 0x44B83ULL, 7, 9},
  };
  bool built = true;
  for (const MagicDivisionCase &testCase : cases) {
    std::string suffix = std::to_string(testCase.ExpectedDivisor);
    built &= buildMagicDivisionFunction(module, "i386_div_" + suffix, testCase,
                                        /*foldCorrectionShift=*/false,
                                        32) != nullptr;
    built &= buildMagicDivisionFunction(module, "i386_folded_div_" + suffix,
                                        testCase,
                                        /*foldCorrectionShift=*/true, 32) !=
             nullptr;
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = built;
  for (const MagicDivisionCase &testCase : cases) {
    std::string suffix = std::to_string(testCase.ExpectedDivisor);
    for (const std::string &name :
         {"i386_div_" + suffix, "i386_folded_div_" + suffix}) {
      llvm::Function *function = module.getFunction(name);
      allFolded &=
          expect(function != nullptr, "i386 magic division function is missing") &&
          expect(functionHasUdivBy(*function, testCase.ExpectedDivisor),
                 "i386 magic multiply chain was not folded back to udiv") &&
          expect(!functionHasMul(*function),
                 "i386 magic multiply chain survived the udiv fold");
    }
  }

  return expect(peephole.ConstantDivisionsRecognized == 2 * std::size(cases),
                "unexpected number of recognized i386 constant divisions") &&
         allFolded &&
         verifyOk(module,
                  "module failed verifier after i386 magic division fold");
}

bool testSignedConstantDivisionMagicFoldI386() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-signed-division-i386", context);
  const MagicDivisionCase cases[] = {
      {3, 1431655766ULL, 0},
      {10, 1717986919ULL, 2},
      {13, 1321528399ULL, 2},
      {100, 1374389535ULL, 5},
      {1000, 274877907ULL, 6},
  };
  for (const MagicDivisionCase &testCase : cases) {
    buildSignedMagicDivisionFunction(module,
                                     "i386_sdiv_" +
                                         std::to_string(testCase.ExpectedDivisor),
                                     testCase, 32);
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = true;
  for (const MagicDivisionCase &testCase : cases) {
    llvm::Function *function = module.getFunction(
        "i386_sdiv_" + std::to_string(testCase.ExpectedDivisor));
    allFolded &=
        expect(function != nullptr, "i386 signed division function is missing") &&
        expect(functionHasSdivBy(*function, testCase.ExpectedDivisor),
               "i386 signed magic chain was not folded back to sdiv") &&
        expect(!functionHasMul(*function),
               "i386 signed magic chain survived the sdiv fold");
  }

  return expect(peephole.SignedConstantDivisionsRecognized == std::size(cases),
                "unexpected number of recognized i386 signed divisions") &&
         expect(peephole.ConstantDivisionsRecognized == 0,
                "i386 signed fold counted as unsigned") &&
         allFolded &&
         verifyOk(module, "module failed verifier after i386 signed fold");
}

bool testSignedConstantDivisionMagicFoldX86_64() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-signed-division-x86-64", context);
  // clang -m64 -O2 -S 的 `int64_t x/d`：imulq + sarq + 加符号位。
  const MagicDivisionCase cases[] = {
      {3, 0x5555555555555556ULL, 0},
      {5, 0x6666666666666667ULL, 1},
      {7, 0x4924924924924925ULL, 1},
      {10, 0x6666666666666667ULL, 2},
      {13, 0x4EC4EC4EC4EC4EC5ULL, 2},
  };
  for (const MagicDivisionCase &testCase : cases) {
    buildSignedMagicDivisionFunction(
        module, "x64_sdiv_" + std::to_string(testCase.ExpectedDivisor),
        testCase, 64);
  }

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool allFolded = true;
  for (const MagicDivisionCase &testCase : cases) {
    llvm::Function *function = module.getFunction(
        "x64_sdiv_" + std::to_string(testCase.ExpectedDivisor));
    allFolded &=
        expect(function != nullptr, "x64 signed division function is missing") &&
        expect(functionHasSdivBy(*function, testCase.ExpectedDivisor),
               "x64 signed magic chain was not folded back to sdiv") &&
        expect(!functionHasMul(*function),
               "x64 signed magic chain survived the sdiv fold");
  }

  return expect(peephole.SignedConstantDivisionsRecognized == std::size(cases),
                "unexpected number of recognized x64 signed divisions") &&
         expect(peephole.ConstantDivisionsRecognized == 0,
                "x64 signed fold counted as unsigned") &&
         allFolded &&
         verifyOk(module, "module failed verifier after x64 signed fold");
}

bool testNarrowProductMagicFold16Bit() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-narrow-product-16", context);
  llvm::Type *i16 = llvm::Type::getInt16Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);

  auto build = [&](llvm::StringRef name, bool isSigned, uint64_t magic,
                   unsigned shift) {
    auto *type = llvm::FunctionType::get(i32, {i16}, false);
    llvm::Function *function = llvm::Function::Create(
        type, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *wide = isSigned
                            ? builder.CreateSExt(function->getArg(0), i32)
                            : builder.CreateZExt(function->getArg(0), i32);
    llvm::Value *product =
        builder.CreateMul(wide, llvm::ConstantInt::get(i32, magic));
    llvm::Value *shifted =
        builder.CreateLShr(product, llvm::ConstantInt::get(i32, shift));
    if (!isSigned) {
      builder.CreateRet(shifted);
      return function;
    }
    llvm::Value *sign =
        builder.CreateLShr(product, llvm::ConstantInt::get(i32, 31));
    builder.CreateRet(builder.CreateAdd(shifted, sign, "quotient"));
    return function;
  };
  build("u16_div3", /*isSigned=*/false, 43691, 17);
  build("s16_div3", /*isSigned=*/true, 21846, 16);

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::Function *unsignedFn = module.getFunction("u16_div3");
  llvm::Function *signedFn = module.getFunction("s16_div3");
  return expect(peephole.ConstantDivisionsRecognized == 1,
                "narrow-product unsigned fold was not counted") &&
         expect(peephole.SignedConstantDivisionsRecognized == 1,
                "narrow-product signed fold was not counted") &&
         expect(unsignedFn != nullptr && functionHasUdivBy(*unsignedFn, 3),
                "16-bit unsigned division was not folded to udiv 3") &&
         expect(signedFn != nullptr && functionHasSdivBy(*signedFn, 3),
                "16-bit signed division was not folded to sdiv 3") &&
         expect(!functionHasMul(*unsignedFn) && !functionHasMul(*signedFn),
                "narrow-product chain survived the fold") &&
         verifyOk(module, "module failed verifier after narrow-product fold");
}

bool testNarrowSourceWideningFold() {
  llvm::LLVMContext context;
  llvm::Module module("summary-ssa-narrow-source", context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i128 = llvm::Type::getInt128Ty(context);
  auto *type = llvm::FunctionType::get(i64, {i32}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_source_div1000", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *narrow = function->getArg(0);
  llvm::Value *dividend = builder.CreateSExt(narrow, i64, "dividend");
  llvm::Value *wide = builder.CreateSExt(narrow, i128);
  llvm::Value *product = builder.CreateNSWMul(
      wide, llvm::ConstantInt::get(i128, 2361183241434822607ULL));
  llvm::Value *high =
      builder.CreateLShr(product, llvm::ConstantInt::get(i128, 64));
  llvm::Value *truncated = builder.CreateTrunc(high, i64);
  llvm::Value *shifted =
      builder.CreateAShr(truncated, llvm::ConstantInt::get(i64, 7));
  llvm::Value *sign =
      builder.CreateLShr(dividend, llvm::ConstantInt::get(i64, 63));
  builder.CreateRet(builder.CreateAdd(shifted, sign, "quotient"));

  auto peephole =
      notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  return expect(peephole.SignedConstantDivisionsRecognized == 1,
                "narrow-source signed division was not recognized") &&
         expect(functionHasSdivBy(*function, 1000),
                "narrow-source signed division did not fold to sdiv 1000") &&
         expect(!functionHasMul(*function),
                "narrow-source chain survived the fold") &&
         verifyOk(module, "module failed verifier after narrow-source fold");
}

// `repz cmpsb` 展开的零次预检查：`store 4, @RCX; %v = load @RCX;
// icmp eq %v, 0; br 出口, 循环`。常量前递后分支应折成"总是进循环"，
// 出口块成为不可达并被删掉。
bool testRepzPrecheckBranchFolds() {
  llvm::LLVMContext context;
  llvm::Module module("peephole-repz-precheck", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "repz_precheck",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rcx,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 4),
                "RCX");
  llvm::Value *loaded = loadRegister(builder, rcx, "RCX", "rcx.old");
  llvm::Value *condition = builder.CreateICmpEQ(
      loaded, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));
  builder.CreateCondBr(condition, exit, loop);
  builder.SetInsertPoint(loop);
  builder.CreateRetVoid();
  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  auto peephole = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);

  return expect(peephole.ConstantStoreLoadForwards == 1,
                "expected the RCX store to be forwarded into the load") &&
         expect(peephole.ConstantBranchesFolded == 1,
                "expected the repz precheck branch to fold") &&
         expect(peephole.UnreachableBlocksRemoved == 1,
                "expected the dead loop-skip block to be removed") &&
         expect(!hasRegisterLoad(*function, "RCX"),
                "forwarded RCX load survived the peephole") &&
         expect(countStoresTo(*function, rcx) == 1,
                "the repz count store must stay in the IR") &&
         expect(entry->getTerminator()->getNumSuccessors() == 1 &&
                    entry->getTerminator()->getSuccessor(0) == loop,
                "precheck branch did not become an unconditional loop edge") &&
         verifyOk(module, "module failed verifier after precheck fold");
}

// 真实调用可能改写寄存器，跨 call 的 store→load 不能前递。
bool testStoreLoadForwardStopsAtCall() {
  llvm::LLVMContext context;
  llvm::Module module("peephole-store-load-call", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *callee = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "external_callee",
      module);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "store_load_call",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rcx,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 4),
                "RCX");
  builder.CreateCall(callee);
  llvm::Value *loaded = loadRegister(builder, rcx, "RCX", "rcx.after");
  llvm::Value *condition = builder.CreateICmpEQ(
      loaded, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));
  builder.CreateCondBr(condition, loop, exit);
  builder.SetInsertPoint(loop);
  builder.CreateRetVoid();
  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  auto peephole = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);

  return expect(peephole.ConstantStoreLoadForwards == 0,
                "store->load must not be forwarded across a real call") &&
         expect(hasRegisterLoad(*function, "RCX"),
                "the load after the call was unexpectedly forwarded") &&
         expect(entry->getTerminator()->getNumSuccessors() == 2,
                "precheck branch after a call must stay conditional") &&
         verifyOk(module, "module failed verifier after call-boundary test");
}

// 非恒定值的 store 这次不前递（它会影响 Summary 看到的寄存器读证据）。
bool testStoreLoadForwardSkipsNonConstantValue() {
  llvm::LLVMContext context;
  llvm::Module module("peephole-store-load-value", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "store_load_value", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> builder(entry);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Value *nonConstant = loadRegister(builder, rdx, "RDX", "rdx_in");
  storeRegister(builder, rcx, nonConstant, "RCX");
  llvm::Value *loaded = loadRegister(builder, rcx, "RCX", "rcx.old");
  llvm::Value *condition = builder.CreateICmpEQ(
      loaded, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));
  builder.CreateCondBr(condition, loop, exit);
  builder.SetInsertPoint(loop);
  builder.CreateRetVoid();
  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  auto peephole = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);

  return expect(peephole.ConstantStoreLoadForwards == 0,
                "non-constant store must not be forwarded") &&
         expect(hasRegisterLoad(*function, "RCX"),
                "non-constant store load was unexpectedly replaced") &&
         verifyOk(module,
                  "module failed verifier after non-constant forward test");
}

// partial_write 改写了寄存器，之前的常量不再有效。
bool testStoreLoadForwardInvalidatedByPartialWrite() {
  llvm::LLVMContext context;
  llvm::Module module("peephole-store-load-partial", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "store_load_partial", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rcx,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 4),
                "RCX");
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rcx->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  builder.CreateCall(
      partialWrite,
      {rcx, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 7),
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 32)});
  llvm::Value *loaded = loadRegister(builder, rcx, "RCX", "rcx.after");
  llvm::Value *condition = builder.CreateICmpEQ(
      loaded, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));
  builder.CreateCondBr(condition, loop, exit);
  builder.SetInsertPoint(loop);
  builder.CreateRetVoid();
  builder.SetInsertPoint(exit);
  builder.CreateRetVoid();

  auto peephole = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);

  return expect(peephole.ConstantStoreLoadForwards == 0,
                "partial write must invalidate the forwarded constant") &&
         expect(hasRegisterLoad(*function, "RCX"),
                "load after partial write was unexpectedly forwarded") &&
         verifyOk(module, "module failed verifier after partial-write test");
}


// setcc(8 位写) + 32 位 and：按"同块低位前缀写"的宽度拆成 8/24 两段。
// 只依赖 and/or/xor 的逐位独立性；高 24 位没有本函数消费者时由后续 DCE 判死。
bool testSetccAndSplitsWideBitwiseByLowPrefixWrite() {
  llvm::LLVMContext context;
  llvm::Module module("peephole-setcc-and-split", context);
  attachTestAbi(module);
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *partialRead8 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, r8->getType(), i8Type, 64, 8);
  auto *partialRead24 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, r8->getType(), llvm::Type::getIntNTy(context, 24), 64, 24);
  auto *partialRead32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, r8->getType(), i32Type, 64, 32);
  auto *partialWrite8 = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, r8->getType(), i8Type, 64, 8);
  auto *partialWrite24 = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, r8->getType(), llvm::Type::getIntNTy(context, 24), 64, 24);
  auto *partialWrite32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, r8->getType(), i32Type, 64, 32);
  (void)partialRead24;
  (void)partialWrite24;
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function =
      llvm::Function::Create(type, llvm::GlobalValue::ExternalLinkage,
                             "setcc_and_split", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *condition = builder.CreateICmpEQ(
      llvm::ConstantInt::get(i64Type, 1), llvm::ConstantInt::get(i64Type, 1));
  llvm::Value *byte = builder.CreateZExt(condition, i8Type);
  // setne %r8b
  builder.CreateCall(partialWrite8, {r8, byte, builder.getInt64(0)});
  // and %r11d, %r8d
  llvm::Value *r8d = builder.CreateCall(partialRead32, {r8, builder.getInt64(0)});
  llvm::Value *r11d = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, r11->getType(), i32Type, 64, 32),
      {r11, builder.getInt64(0)});
  llvm::Value *andValue = builder.CreateAnd(r8d, r11d);
  builder.CreateCall(partialWrite32, {r8, andValue, builder.getInt64(0)});
  builder.CreateCall(partialWrite32, {r8, builder.getInt32(0), builder.getInt64(32)});
  // test %r8b,%r8b
  llvm::Value *low = builder.CreateCall(partialRead8, {r8, builder.getInt64(0)});
  llvm::Value *isZero = builder.CreateICmpEQ(low, llvm::ConstantInt::get(i8Type, 0));
  llvm::BasicBlock *taken = llvm::BasicBlock::Create(context, "taken", function);
  llvm::BasicBlock *fallthroughBlock =
      llvm::BasicBlock::Create(context, "fallthrough", function);
  builder.CreateCondBr(isZero, taken, fallthroughBlock);
  builder.SetInsertPoint(taken);
  builder.CreateRetVoid();
  builder.SetInsertPoint(fallthroughBlock);
  builder.CreateRetVoid();

  auto peephole = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  unsigned and8 = 0;
  unsigned and24 = 0;
  unsigned and32 = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *op = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (op == nullptr || op->getOpcode() != llvm::Instruction::And) {
      continue;
    }
    unsigned width = op->getType()->getIntegerBitWidth();
    if (width == 8) ++and8;
    else if (width == 24) ++and24;
    else if (width == 32) ++and32;
  }
  return expect(peephole.BitwiseSplitSites == 1,
                "expected exactly one split bitwise site") &&
         expect(and8 == 1 && and24 == 1 && and32 == 0,
                "expected the 32-bit and to be split into 8 + 24 bits") &&
         verifyOk(module, "module failed verifier after setcc+and split test");
}

} // namespace


// `xor eax,eax` 的常量 0 必须能前递到拆段产生的 `partial_read.i64.i24(@R8, 8)`：
// 折成常量之后 `and i24` 整条消失，`R11[8:32)` 不再被记成使用（hexx64 的
// R9/RCX 中段活跃性源头，见 logs/20261129-10）。
bool testConstantPartialReadForwardFoldsAndZero() {
  llvm::LLVMContext context;
  llvm::Module module("peephole-constant-partial-read-forward", context);
  attachTestAbi(module);
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r11 = createRegisterGlobal(module, "R11");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *partialRead8 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, r8->getType(), i8Type, 64, 8);
  auto *partialRead32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, r8->getType(), i32Type, 64, 32);
  auto *partialWrite8 = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, r8->getType(), i8Type, 64, 8);
  auto *partialWrite32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, r8->getType(), i32Type, 64, 32);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "const_forward_and", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  // xor eax,eax：整寄存器写常量 0（lifter 落成 store，不是 partial_write）。
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0), r8);
  llvm::Value *condition = builder.CreateICmpEQ(
      llvm::ConstantInt::get(i64Type, 1), llvm::ConstantInt::get(i64Type, 1));
  llvm::Value *byte = builder.CreateZExt(condition, i8Type);
  // setne %r8b：只盖低 8 位，高 24 位保持 0。
  builder.CreateCall(partialWrite8, {r8, byte, builder.getInt64(0)});
  // and %r11d, %r8d
  llvm::Value *r8d = builder.CreateCall(partialRead32, {r8, builder.getInt64(0)});
  llvm::Value *r11d = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, r11->getType(), i32Type, 64, 32),
      {r11, builder.getInt64(0)});
  llvm::Value *andValue = builder.CreateAnd(r8d, r11d);
  builder.CreateCall(partialWrite32, {r8, andValue, builder.getInt64(0)});
  builder.CreateCall(partialWrite32, {r8, builder.getInt32(0), builder.getInt64(32)});
  // test %r8b,%r8b
  llvm::Value *low = builder.CreateCall(partialRead8, {r8, builder.getInt64(0)});
  llvm::Value *isZero =
      builder.CreateICmpEQ(low, llvm::ConstantInt::get(i8Type, 0));
  llvm::BasicBlock *taken = llvm::BasicBlock::Create(context, "taken", function);
  llvm::BasicBlock *fallthroughBlock =
      llvm::BasicBlock::Create(context, "fallthrough", function);
  builder.CreateCondBr(isZero, taken, fallthroughBlock);
  builder.SetInsertPoint(taken);
  builder.CreateRetVoid();
  builder.SetInsertPoint(fallthroughBlock);
  builder.CreateRetVoid();

  auto peephole = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  unsigned and24 = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *op = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (op != nullptr && op->getOpcode() == llvm::Instruction::And &&
        op->getType()->isIntegerTy(24)) {
      ++and24;
    }
  }
  return expect(peephole.BitwiseSplitSites == 1,
                "expected exactly one split bitwise site") &&
         expect(and24 == 0,
                "constant 0 should fold the 24-bit and away") &&
         expect(countPartialReadCalls(*function, r11, 8, 24) == 0,
                "R11 high 24-bit read should be gone") &&
         verifyOk(module, "module failed verifier after constant forward test");
}

// `setne %cl; mov %ecx, %ebx`：32 位纯拷贝按 [0,8)/[8,32) 拆成两段读+写，
// 只有被读的那一段留下（hexx64 的 FUN_8fd00，见 logs/20261129-10）。
bool testNarrowWriteWideCopySplitsIntoHalves() {
  llvm::LLVMContext context;
  llvm::Module module("peephole-narrow-write-wide-copy", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *partialRead8 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, rcx->getType(), i8Type, 64, 8);
  auto *partialRead32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
      module, rcx->getType(), i32Type, 64, 32);
  auto *partialWrite8 = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, rcx->getType(), i8Type, 64, 8);
  auto *partialWrite32 = notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
      module, rbx->getType(), i32Type, 64, 32);
  auto *type = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      type, llvm::GlobalValue::ExternalLinkage, "narrow_copy", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  // setne %cl
  llvm::Value *condition = builder.CreateICmpEQ(
      llvm::ConstantInt::get(i64Type, 1), llvm::ConstantInt::get(i64Type, 1));
  llvm::Value *byte = builder.CreateZExt(condition, i8Type);
  builder.CreateCall(partialWrite8, {rcx, byte, builder.getInt64(0)});
  // mov %ecx, %ebx（GCC 规避 partial-register stall 的写法）
  llvm::Value *ecx = builder.CreateCall(partialRead32, {rcx, builder.getInt64(0)});
  builder.CreateCall(partialWrite32, {rbx, ecx, builder.getInt64(0)});
  builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rbx->getType(), i32Type, 64, 32),
      {rbx, builder.getInt32(0), builder.getInt64(32)});
  // and %al, %bl：只读 RBX[0:8)
  llvm::Value *bl = builder.CreateCall(
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rbx->getType(), i8Type, 64, 8),
      {rbx, builder.getInt64(0)});
  llvm::Value *al = builder.CreateCall(partialRead8, {rax, builder.getInt64(0)});
  llvm::Value *andValue = builder.CreateAnd(bl, al);
  builder.CreateStore(andValue,
                      new llvm::GlobalVariable(
                          module, i8Type, false,
                          llvm::GlobalValue::ExternalLinkage, nullptr, "sink8"));
  builder.CreateRetVoid();

  auto peephole = notdec::bin2llvm::runNativeRegisterPreSummaryPeephole(module);
  return expect(peephole.NarrowCopySites == 1,
                "expected one narrow-write wide-copy split") &&
         expect(countPartialReadCalls(*function, rcx, 0, 8) == 1,
                "copy source should keep an 8-bit read") &&
         expect(countPartialReadCalls(*function, rcx, 8, 24) == 1,
                "copy source should get a separate high 24-bit read") &&
         expect(countPartialReadCalls(*function, rcx, 0, 32) == 0,
                "the 32-bit copy read should be gone") &&
         verifyOk(module, "module failed verifier after narrow copy test");
}

bool testPtrToIntChainRecoveredToGep() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-chain-gep", context);
  module.setDataLayout("e-p:64:64:64");
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {ptrType, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "ptr_chain_gep",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *base = function->getArg(0);
  llvm::Value *dynamicOffset = function->getArg(1);
  llvm::Value *baseInt = builder.CreatePtrToInt(base, i64Type, "base.int");
  llvm::Value *plusConst = builder.CreateAdd(
      baseInt, llvm::ConstantInt::get(i64Type, 8), "plus.const");
  llvm::Value *plusDynamic =
      builder.CreateAdd(plusConst, dynamicOffset, "plus.dynamic");
  llvm::Value *minusConst = builder.CreateSub(
      plusDynamic, llvm::ConstantInt::get(i64Type, 4), "minus.const");
  llvm::Value *recovered = builder.CreateIntToPtr(minusConst, ptrType);
  builder.CreateStore(llvm::ConstantInt::get(i8Type, 1), recovered);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned gepCount = 0;
  bool allI8GepWithoutInbounds = true;
  bool hasIntToPtr = false;
  bool hasPtrToInt = false;
  bool hasIntegerAddOrSub = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
      ++gepCount;
      allI8GepWithoutInbounds &=
          gep->getSourceElementType() == i8Type && !gep->isInBounds();
    }
    hasIntToPtr |= llvm::isa<llvm::IntToPtrInst>(&inst);
    hasPtrToInt |= llvm::isa<llvm::PtrToIntInst>(&inst);
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      hasIntegerAddOrSub |=
          binary->getOpcode() == llvm::Instruction::Add ||
          binary->getOpcode() == llvm::Instruction::Sub;
    }
  }
  return expect(summary.PointerChainsRecovered == 1,
                "ptrtoint add/sub chain was not counted as recovered") &&
         expect(!hasIntToPtr, "recovered chain kept the inttoptr") &&
         expect(!hasPtrToInt, "dead integer chain kept the ptrtoint") &&
         expect(!hasIntegerAddOrSub,
                "dead integer add/sub chain was not cleaned up") &&
         expect(gepCount == 3, "ptrtoint add/sub chain did not yield 3 GEPs") &&
         expect(allI8GepWithoutInbounds,
                "recovered pointer GEP must be i8 and non-inbounds") &&
         verifyOk(module, "module failed verifier after ptrtoint chain GEP");
}

bool testPtrToIntSelectWithNullRecovered() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-chain-select-null", context);
  module.setDataLayout("e-p:64:64:64");
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context),
      {ptrType, llvm::Type::getInt1Ty(context)}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "ptr_chain_select_null", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *base = function->getArg(0);
  llvm::Value *condition = function->getArg(1);
  llvm::Value *baseInt = builder.CreatePtrToInt(base, i64Type, "base.int");
  llvm::Value *selected = builder.CreateSelect(
      condition, baseInt, llvm::ConstantInt::get(i64Type, 0), "selected");
  llvm::Value *recovered = builder.CreateIntToPtr(selected, ptrType);
  builder.CreateStore(llvm::ConstantInt::get(i8Type, 0), recovered);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::SelectInst *ptrSelect = nullptr;
  bool hasIntToPtr = false;
  bool hasPtrToInt = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
      if (select->getType()->isPointerTy()) {
        ptrSelect = select;
      }
    }
    hasIntToPtr |= llvm::isa<llvm::IntToPtrInst>(&inst);
    hasPtrToInt |= llvm::isa<llvm::PtrToIntInst>(&inst);
  }
  return expect(summary.PointerChainsRecovered == 1,
                "ptrtoint select chain was not counted as recovered") &&
         expect(!hasIntToPtr, "select chain kept the inttoptr") &&
         expect(!hasPtrToInt, "dead select chain kept the ptrtoint") &&
         expect(ptrSelect != nullptr,
                "select chain did not produce a ptr-typed select") &&
         expect(ptrSelect != nullptr && ptrSelect->getTrueValue() == base,
                "ptr select true operand is not the original base ptr") &&
         expect(ptrSelect != nullptr &&
                    llvm::isa<llvm::ConstantPointerNull>(
                        ptrSelect->getFalseValue()),
                "ptr select false operand is not ptr null") &&
         verifyOk(module, "module failed verifier after ptrtoint select chain");
}

bool testPtrToIntLoopPhiRecovered() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-chain-loop-phi", context);
  module.setDataLayout("e-p:64:64:64");
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {ptrType}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "ptr_chain_loop",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *baseInt =
      entryBuilder.CreatePtrToInt(function->getArg(0), i64Type, "base.int");
  entryBuilder.CreateBr(loop);

  llvm::IRBuilder<> loopBuilder(loop);
  llvm::PHINode *pointerInt = loopBuilder.CreatePHI(i64Type, 2, "p");
  llvm::PHINode *counter = loopBuilder.CreatePHI(i32Type, 2, "counter");
  llvm::Value *next =
      loopBuilder.CreateAdd(pointerInt, llvm::ConstantInt::get(i64Type, 8),
                            "next");
  llvm::Value *incremented =
      loopBuilder.CreateAdd(counter, llvm::ConstantInt::get(i32Type, 1), "inc");
  llvm::Value *recovered = loopBuilder.CreateIntToPtr(pointerInt, ptrType);
  loopBuilder.CreateStore(llvm::ConstantInt::get(i8Type, 1), recovered);
  llvm::Value *condition = loopBuilder.CreateICmpULT(
      incremented, llvm::ConstantInt::get(i32Type, 4), "cond");
  loopBuilder.CreateCondBr(condition, loop, exit);
  pointerInt->addIncoming(baseInt, entry);
  pointerInt->addIncoming(next, loop);
  counter->addIncoming(llvm::ConstantInt::get(i32Type, 0), entry);
  counter->addIncoming(incremented, loop);

  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::PHINode *ptrPhi = nullptr;
  llvm::GetElementPtrInst *stepGep = nullptr;
  bool hasIntToPtr = false;
  bool hasI64Phi = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getType()->isPointerTy()) {
        ptrPhi = phi;
      }
      if (phi->getType()->isIntegerTy(64)) {
        hasI64Phi = true;
      }
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
      stepGep = gep;
    }
    hasIntToPtr |= llvm::isa<llvm::IntToPtrInst>(&inst);
  }
  llvm::ConstantInt *stepIndex =
      stepGep == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ConstantInt>(stepGep->getOperand(1));
  return expect(summary.PointerChainsRecovered == 1,
                "loop pointer phi was not counted as recovered") &&
         expect(!hasIntToPtr, "loop chain kept the inttoptr") &&
         expect(!hasI64Phi, "dead i64 loop phi chain was not cleaned up") &&
         expect(ptrPhi != nullptr && ptrPhi->getParent() == loop &&
                    ptrPhi->getNumIncomingValues() == 2,
                "loop chain did not produce a ptr loop phi") &&
         expect(stepGep != nullptr,
                "loop chain did not produce a pointer step GEP") &&
         expect(stepGep != nullptr && stepGep->getSourceElementType() == i8Type &&
                    !stepGep->isInBounds(),
                "loop step GEP must be i8 and non-inbounds") &&
         expect(stepGep != nullptr && stepGep->getPointerOperand() == ptrPhi,
                "loop step GEP base is not the recovered ptr phi") &&
         expect(stepIndex != nullptr && stepIndex->getSExtValue() == 8,
                "loop step GEP index is not 8") &&
         verifyOk(module, "module failed verifier after ptrtoint loop phi");
}

bool testPtrToIntPtrToIntSumNotRecovered() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-chain-two-ptrs", context);
  module.setDataLayout("e-p:64:64:64");
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {ptrType, ptrType}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "ptr_chain_two_sources", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *lhsInt = builder.CreatePtrToInt(function->getArg(0), i64Type);
  llvm::Value *rhsInt = builder.CreatePtrToInt(function->getArg(1), i64Type);
  llvm::Value *sum = builder.CreateAdd(lhsInt, rhsInt, "sum");
  llvm::Value *recovered = builder.CreateIntToPtr(sum, ptrType);
  builder.CreateStore(llvm::ConstantInt::get(i8Type, 1), recovered);
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned intToPtrCount = 0;
  unsigned ptrToIntCount = 0;
  unsigned gepCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    intToPtrCount += llvm::isa<llvm::IntToPtrInst>(&inst) ? 1 : 0;
    ptrToIntCount += llvm::isa<llvm::PtrToIntInst>(&inst) ? 1 : 0;
    gepCount += llvm::isa<llvm::GetElementPtrInst>(&inst) ? 1 : 0;
  }
  return expect(summary.PointerChainsRecovered == 0,
                "sum of two ptrtoint values must not be recovered") &&
         expect(intToPtrCount == 1,
                "sum-of-ptrs inttoptr must be left untouched") &&
         expect(ptrToIntCount == 2,
                "sum-of-ptrs ptrtoint seeds must be left untouched") &&
         expect(gepCount == 0,
                "sum of two ptrtoint values must not create a GEP") &&
         verifyOk(module, "module failed verifier after sum-of-ptrs skip");
}

bool testIntToPtrFromIntegerOrZeroPhiNotRecovered() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-chain-no-source", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);

  auto *intArgType =
      llvm::FunctionType::get(voidType, {ptrType, i64Type}, false);
  llvm::Function *intArgFunction = llvm::Function::Create(
      intArgType, llvm::GlobalValue::ExternalLinkage, "ptr_chain_int_arg",
      module);
  llvm::BasicBlock *intEntry =
      llvm::BasicBlock::Create(context, "entry", intArgFunction);
  llvm::IRBuilder<> intBuilder(intEntry);
  llvm::Value *intPtr =
      intBuilder.CreateIntToPtr(intArgFunction->getArg(1), ptrType);
  intBuilder.CreateStore(llvm::ConstantInt::get(i8Type, 1), intPtr);
  intBuilder.CreateRetVoid();

  auto *zeroPhiType =
      llvm::FunctionType::get(voidType, {ptrType, llvm::Type::getInt1Ty(context)},
                              false);
  llvm::Function *zeroPhiFunction = llvm::Function::Create(
      zeroPhiType, llvm::GlobalValue::ExternalLinkage, "ptr_chain_zero_phi",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", zeroPhiFunction);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", zeroPhiFunction);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", zeroPhiFunction);
  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateBr(loop);
  llvm::IRBuilder<> loopBuilder(loop);
  llvm::PHINode *zeroPhi = loopBuilder.CreatePHI(i64Type, 2, "zero");
  llvm::Value *zeroPtr = loopBuilder.CreateIntToPtr(zeroPhi, ptrType);
  loopBuilder.CreateStore(llvm::ConstantInt::get(i8Type, 1), zeroPtr);
  loopBuilder.CreateCondBr(zeroPhiFunction->getArg(1), loop, exit);
  zeroPhi->addIncoming(llvm::ConstantInt::get(i64Type, 0), entry);
  zeroPhi->addIncoming(zeroPhi, loop);
  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned intToPtrCount = 0;
  unsigned gepCount = 0;
  for (llvm::Function &function : module) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      intToPtrCount += llvm::isa<llvm::IntToPtrInst>(&inst) ? 1 : 0;
      gepCount += llvm::isa<llvm::GetElementPtrInst>(&inst) ? 1 : 0;
    }
  }
  return expect(summary.PointerChainsRecovered == 0,
                "integer arg / zero phi inttoptr must not be recovered") &&
         expect(intToPtrCount == 2,
                "unrelated inttoptr instructions were modified") &&
         expect(gepCount == 0,
                "integer arg / zero phi must not create GEPs") &&
         verifyOk(module,
                  "module failed verifier after unrelated inttoptr skip");
}

// 函数指针加载提升：外部内存槽（函数内无 store）的
// `load i64 -> inttoptr -> call` 提升为 `load ptr -> call`；被 store i64
// 写过的本地槽保持原样，避免 store i64 + load ptr 的 provenance 风险。
bool testFunctionPointerLoadLiftAndStoreGuard() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-fnptr-load-lift", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *callType = llvm::FunctionType::get(voidType, {}, false);

  llvm::Function *externalSlot = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "fnptr_external_slot", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", externalSlot));
    llvm::Value *bits =
        builder.CreateLoad(i64Type, externalSlot->getArg(0), "fn.bits");
    llvm::Value *fp = builder.CreateIntToPtr(bits, ptrType, "fn.ptr");
    llvm::CallInst *call = builder.CreateCall(callType, fp);
    call->setTailCall(true);
    builder.CreateRetVoid();
  }

  llvm::Function *storedSlot = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "fnptr_stored_slot",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", storedSlot));
    llvm::AllocaInst *slot =
        builder.CreateAlloca(i64Type, nullptr, "fn.slot");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 42), slot);
    llvm::Value *bits = builder.CreateLoad(i64Type, slot, "fn.bits");
    llvm::Value *fp = builder.CreateIntToPtr(bits, ptrType, "fn.ptr");
    builder.CreateCall(callType, fp);
    builder.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  const llvm::CallBase *externalCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*externalSlot)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      externalCall = call;
    }
  }
  const llvm::CallBase *storedCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*storedSlot)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      storedCall = call;
    }
  }
  bool externalCalleeIsPtrLoad = false;
  if (externalCall != nullptr) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(
        externalCall->getCalledOperand()->stripPointerCasts());
    externalCalleeIsPtrLoad =
        load != nullptr && load->getType()->isPointerTy();
  }
  bool storedCalleeStillIntToPtr = false;
  if (storedCall != nullptr) {
    storedCalleeStillIntToPtr =
        llvm::isa<llvm::IntToPtrInst>(
            storedCall->getCalledOperand()->stripPointerCasts());
  }
  return expect(summary.FunctionPointerLoadsLifted == 1,
                "function pointer load lift count mismatch") &&
         expect(externalCalleeIsPtrLoad,
                "external function pointer load was not lifted to ptr") &&
         expect(storedCalleeStillIntToPtr,
                "stored i64 slot must not be lifted to load ptr") &&
         verifyOk(module,
                  "module failed verifier after function pointer load lift");
}

// 共享同一 `inttoptr(load i64)` 的两个间接调用：提升时同一 inttoptr 只能
// erase 一次，不能因重复 erase 触发 UAF；两个调用都要改指向新的 `load ptr`。
bool testFunctionPointerLoadLiftSharedIntToPtr() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-fnptr-shared-inttoptr", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *callType = llvm::FunctionType::get(voidType, {}, false);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "fnptr_shared_inttoptr", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *bits =
        builder.CreateLoad(i64Type, function->getArg(0), "fn.bits");
    llvm::Value *fp = builder.CreateIntToPtr(bits, ptrType, "fn.ptr");
    builder.CreateCall(callType, fp);
    builder.CreateCall(callType, fp);
    builder.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned indirectCalls = 0;
  unsigned pointerTargetLoads = 0;
  bool hasIntToPtr = false;
  for (const llvm::Instruction &inst : llvm::instructions(*function)) {
    if (const auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
      (void)intToPtr;
      hasIntToPtr = true;
    }
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getType()->isPointerTy()) {
        ++pointerTargetLoads;
      }
    }
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() != nullptr) {
        continue;
      }
      ++indirectCalls;
      auto *load = llvm::dyn_cast<llvm::LoadInst>(
          call->getCalledOperand()->stripPointerCastsSameRepresentation());
      if (load == nullptr || !load->getType()->isPointerTy()) {
        return expect(false,
                      "shared inttoptr indirect call was not lifted to load ptr");
      }
    }
  }
  return expect(summary.FunctionPointerLoadsLifted == 1,
                "shared function pointer load lift count mismatch") &&
         expect(indirectCalls == 2,
                "shared inttoptr indirect calls disappeared") &&
         expect(pointerTargetLoads == 1,
                "shared function pointer load was not lifted exactly once") &&
         expect(!hasIntToPtr,
                "shared inttoptr survived function pointer load lift") &&
         verifyOk(module,
                  "module failed verifier after shared inttoptr lift");
}

// 逃逸 alloca（地址被 store 到外部指针）再被外部指针上的 `store i64` 写入：
// 逃逸 alloca 与外部指针保守视为可能别名，不得提升 load。
bool testFunctionPointerLoadLiftEscapedAllocaGuard() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-fnptr-escaped-alloca", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *callType = llvm::FunctionType::get(voidType, {}, false);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "fnptr_escaped_alloca_store", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::AllocaInst *slot = builder.CreateAlloca(i64Type, nullptr, "fn.slot");
    llvm::Value *alias = function->getArg(0);
    builder.CreateStore(slot, alias);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 42), alias);
    llvm::Value *bits = builder.CreateLoad(i64Type, slot, "fn.bits");
    llvm::Value *fp = builder.CreateIntToPtr(bits, ptrType, "fn.ptr");
    builder.CreateCall(callType, fp);
    builder.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  const llvm::CallBase *indirectCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*function)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() == nullptr) {
        indirectCall = call;
      }
    }
  }
  bool calleeStillIntToPtr = false;
  if (indirectCall != nullptr) {
    calleeStillIntToPtr =
        llvm::isa<llvm::IntToPtrInst>(
            indirectCall->getCalledOperand()->stripPointerCastsSameRepresentation());
  }
  return expect(summary.FunctionPointerLoadsLifted == 0,
                "escaped alloca slot must not be lifted to load ptr") &&
         expect(calleeStillIntToPtr,
                "escaped alloca indirect call lost its inttoptr") &&
         verifyOk(module,
                  "module failed verifier after escaped alloca lift guard");
}

// load 之前存在可能写内存的调用：对来自参数指针的槽保守不提升。
bool testFunctionPointerLoadLiftWriteCallBeforeLoadGuard() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-fnptr-write-call-before-load", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *callType = llvm::FunctionType::get(voidType, {}, false);

  llvm::Function *writer = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "external_writer", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "fnptr_param_write_call", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    builder.CreateCall(callType, writer);
    llvm::Value *bits =
        builder.CreateLoad(i64Type, function->getArg(0), "fn.bits");
    llvm::Value *fp = builder.CreateIntToPtr(bits, ptrType, "fn.ptr");
    builder.CreateCall(callType, fp);
    builder.CreateRetVoid();
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  const llvm::CallBase *indirectCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*function)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() == nullptr) {
        indirectCall = call;
      }
    }
  }
  bool calleeStillIntToPtr = false;
  if (indirectCall != nullptr) {
    calleeStillIntToPtr =
        llvm::isa<llvm::IntToPtrInst>(
            indirectCall->getCalledOperand()->stripPointerCastsSameRepresentation());
  }
  return expect(summary.FunctionPointerLoadsLifted == 0,
                "load after a may-write call must not be lifted") &&
         expect(calleeStillIntToPtr,
                "write-call guard indirect call lost its inttoptr") &&
         verifyOk(module,
                  "module failed verifier after write-call lift guard");
}

// 正例 1：菱形合流点的 i8+i8+i16+i32 四片 PHI 合并为单个 i64 PHI，
// 随后 recoverPtrToIntChains 能把合流后的 inttoptr 恢复成指针 PHI。
bool testPhiCoalescingDiamondFourSlices() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-coalesce-diamond", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "phi_coalesce_sink");
  auto *functionType = llvm::FunctionType::get(
      voidType, {ptrType, ptrType, i1Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_diamond", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *srcA =
      entryBuilder.CreatePtrToInt(function->getArg(0), i64Type, "src.a");
  llvm::Value *srcB =
      entryBuilder.CreatePtrToInt(function->getArg(1), i64Type, "src.b");
  entryBuilder.CreateCondBr(function->getArg(2), left, right);

  struct SplitValues {
    llvm::Value *lo = nullptr;
    llvm::Value *byte1 = nullptr;
    llvm::Value *half = nullptr;
    llvm::Value *high = nullptr;
  };
  auto emitSplits = [&](llvm::BasicBlock *block, llvm::Value *source,
                        const char *prefix) {
    llvm::IRBuilder<> builder(block);
    SplitValues values;
    values.lo = builder.CreateTrunc(source, i8Type, (std::string(prefix) + ".lo").c_str());
    llvm::Value *shr1 = builder.CreateLShr(
        source, llvm::ConstantInt::get(i64Type, 8),
        (std::string(prefix) + ".s1").c_str());
    values.byte1 =
        builder.CreateTrunc(shr1, i8Type, (std::string(prefix) + ".b1").c_str());
    llvm::Value *shr2 = builder.CreateLShr(
        source, llvm::ConstantInt::get(i64Type, 16),
        (std::string(prefix) + ".s2").c_str());
    values.half = builder.CreateTrunc(shr2, i16Type,
                                      (std::string(prefix) + ".w16").c_str());
    llvm::Value *shr3 = builder.CreateLShr(
        source, llvm::ConstantInt::get(i64Type, 32),
        (std::string(prefix) + ".s3").c_str());
    values.high = builder.CreateTrunc(shr3, i32Type,
                                      (std::string(prefix) + ".w32").c_str());
    builder.CreateBr(merge);
    return values;
  };
  SplitValues leftValues = emitSplits(left, srcA, "left");
  SplitValues rightValues = emitSplits(right, srcB, "right");

  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *p0 = mergeBuilder.CreatePHI(i8Type, 2, "RAX.range_summary_ssa");
  llvm::PHINode *p1 = mergeBuilder.CreatePHI(i8Type, 2, "RAX.range_summary_ssa.1");
  llvm::PHINode *p2 =
      mergeBuilder.CreatePHI(i16Type, 2, "RAX.range_summary_ssa.2");
  llvm::PHINode *p3 =
      mergeBuilder.CreatePHI(i32Type, 2, "RAX.range_summary_ssa.3");
  p0->addIncoming(leftValues.lo, left);
  p0->addIncoming(rightValues.lo, right);
  p0->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RAX", 0));
  p1->addIncoming(leftValues.byte1, left);
  p1->addIncoming(rightValues.byte1, right);
  p1->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RAX", 8));
  p2->addIncoming(leftValues.half, left);
  p2->addIncoming(rightValues.half, right);
  p2->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RAX", 16));
  p3->addIncoming(leftValues.high, left);
  p3->addIncoming(rightValues.high, right);
  p3->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RAX", 32));

  llvm::Value *z0 = mergeBuilder.CreateZExt(p0, i64Type, "concat.z0");
  llvm::Value *z1 = mergeBuilder.CreateZExt(p1, i64Type, "concat.z1");
  llvm::Value *sh1 = mergeBuilder.CreateShl(
      z1, llvm::ConstantInt::get(i64Type, 8), "concat.sh1");
  auto *or01 = llvm::cast<llvm::PossiblyDisjointInst>(
      mergeBuilder.CreateOr(z0, sh1, "concat.or01"));
  or01->setIsDisjoint(true);
  llvm::Value *z2 = mergeBuilder.CreateZExt(p2, i64Type, "concat.z2");
  llvm::Value *sh2 = mergeBuilder.CreateShl(
      z2, llvm::ConstantInt::get(i64Type, 16), "concat.sh2");
  auto *or012 = llvm::cast<llvm::PossiblyDisjointInst>(
      mergeBuilder.CreateOr(or01, sh2, "concat.or012"));
  or012->setIsDisjoint(true);
  llvm::Value *z3 = mergeBuilder.CreateZExt(p3, i64Type, "concat.z3");
  llvm::Value *sh3 = mergeBuilder.CreateShl(
      z3, llvm::ConstantInt::get(i64Type, 32), "concat.sh3");
  auto *root = llvm::cast<llvm::PossiblyDisjointInst>(
      mergeBuilder.CreateOr(or012, sh3, "concat.root"));
  root->setIsDisjoint(true);
  llvm::Value *pointer =
      mergeBuilder.CreateIntToPtr(root, ptrType, "merged.ptr");
  llvm::Value *loaded =
      mergeBuilder.CreateLoad(i64Type, pointer, "merged.load");
  mergeBuilder.CreateStore(loaded, sink);
  mergeBuilder.CreateStore(root, sink);
  mergeBuilder.CreateBr(exit);

  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::PHINode *widePhi = nullptr;
  unsigned summaryPhiCount = 0;
  unsigned intToPtrCount = 0;
  unsigned shlCount = 0;
  unsigned orCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
        ++summaryPhiCount;
        if (phi->getType() == i64Type) {
          widePhi = phi;
        }
      }
    }
    intToPtrCount += llvm::isa<llvm::IntToPtrInst>(&inst) ? 1 : 0;
    shlCount += llvm::isa<llvm::ShlOperator>(&inst) ? 1 : 0;
    orCount += llvm::isa<llvm::BinaryOperator>(&inst) &&
                       inst.getOpcode() == llvm::Instruction::Or
                   ? 1
                   : 0;
  }
  llvm::MDNode *wideMetadata =
      widePhi == nullptr
          ? nullptr
          : widePhi->getMetadata("notdec.register.summary_ssa.phi");
  llvm::ConstantInt *wideOffset =
      wideMetadata != nullptr && wideMetadata->getNumOperands() >= 2
          ? llvm::mdconst::dyn_extract<llvm::ConstantInt>(
                wideMetadata->getOperand(1))
          : nullptr;
  return expect(summary.PhiGroupsCoalesced == 1,
                "diamond four-slice group was not coalesced") &&
         expect(summary.PointerChainsRecovered == 1,
                "ptrtoint chain did not continue after coalescing") &&
         expect(summaryPhiCount == 1,
                "old slice PHIs were not fully replaced") &&
         expect(widePhi != nullptr && widePhi->getParent() == merge &&
                    widePhi->getNumIncomingValues() == 2,
                "coalesced i64 PHI is missing or malformed") &&
         expect(wideOffset != nullptr && wideOffset->getZExtValue() == 0,
                "coalesced PHI metadata does not record bit offset 0") &&
         expect(intToPtrCount == 0,
                "inttoptr was not recovered to a pointer PHI") &&
         expect(shlCount == 0 && orCount == 0,
                "dead concat instructions remained after coalescing") &&
         verifyOk(module,
                  "module failed verifier after diamond phi coalescing");
}

// 正例 2：双块循环 SCC (i8+i56) 的两组切片 PHI 同时合并为 i64 PHI，
// 循环内不再残留 i56 与移位/按位或拼接。
bool testPhiCoalescingLoopSccI8I56() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-coalesce-loop-scc", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i56Type = llvm::IntegerType::get(context, 56);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_loop_scc", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loopA =
      llvm::BasicBlock::Create(context, "loop_a", function);
  llvm::BasicBlock *loopB =
      llvm::BasicBlock::Create(context, "loop_b", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *initial = function->getArg(1);
  llvm::Value *initialLo =
      entryBuilder.CreateTrunc(initial, i8Type, "init.lo");
  llvm::Value *initialShr = entryBuilder.CreateLShr(
      initial, llvm::ConstantInt::get(i64Type, 8), "init.shr");
  llvm::Value *initialHi =
      entryBuilder.CreateTrunc(initialShr, i56Type, "init.hi");
  entryBuilder.CreateBr(loopA);

  llvm::IRBuilder<> loopABuilder(loopA);
  llvm::PHINode *a0 = loopABuilder.CreatePHI(i8Type, 2, "RBX.range_summary_ssa");
  llvm::PHINode *a1 =
      loopABuilder.CreatePHI(i56Type, 2, "RBX.range_summary_ssa.1");
  a0->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RBX", 0));
  a1->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RBX", 8));
  llvm::Value *az0 = loopABuilder.CreateZExt(a0, i64Type, "concat.z0");
  llvm::Value *az1 = loopABuilder.CreateZExt(a1, i64Type, "concat.z1");
  llvm::Value *ash1 = loopABuilder.CreateShl(
      az1, llvm::ConstantInt::get(i64Type, 8), "concat.sh");
  auto *wideA = llvm::cast<llvm::PossiblyDisjointInst>(
      loopABuilder.CreateOr(az0, ash1, "concat.wide"));
  wideA->setIsDisjoint(true);
  llvm::Value *next =
      loopABuilder.CreateAdd(wideA, llvm::ConstantInt::get(i64Type, 4),
                             "loop.next");
  llvm::Value *nextLo =
      loopABuilder.CreateTrunc(next, i8Type, "next.lo");
  llvm::Value *nextShr = loopABuilder.CreateLShr(
      next, llvm::ConstantInt::get(i64Type, 8), "next.shr");
  llvm::Value *nextHi =
      loopABuilder.CreateTrunc(nextShr, i56Type, "next.hi");
  loopABuilder.CreateCondBr(function->getArg(0), loopB, exit);

  llvm::IRBuilder<> loopBBuilder(loopB);
  llvm::PHINode *b0 = loopBBuilder.CreatePHI(i8Type, 1, "RBX.range_summary_ssa");
  llvm::PHINode *b1 =
      loopBBuilder.CreatePHI(i56Type, 1, "RBX.range_summary_ssa.1");
  b0->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RBX", 0));
  b1->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RBX", 8));
  b0->addIncoming(nextLo, loopA);
  b1->addIncoming(nextHi, loopA);
  loopBBuilder.CreateBr(loopA);
  a0->addIncoming(initialLo, entry);
  a0->addIncoming(b0, loopB);
  a1->addIncoming(initialHi, entry);
  a1->addIncoming(b1, loopB);

  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned summaryPhiCount = 0;
  unsigned i64PhiCount = 0;
  unsigned i56ValueCount = 0;
  unsigned shlCount = 0;
  unsigned orCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
        ++summaryPhiCount;
        if (phi->getType() == i64Type) {
          ++i64PhiCount;
        }
      }
    }
    auto isI56 = [&](llvm::Type *type) {
      auto *intType = llvm::dyn_cast<llvm::IntegerType>(type);
      return intType != nullptr && intType->getBitWidth() == 56;
    };
    if (isI56(inst.getType())) {
      ++i56ValueCount;
    }
    for (llvm::Value *operand : inst.operands()) {
      if (isI56(operand->getType())) {
        ++i56ValueCount;
      }
    }
    shlCount += llvm::isa<llvm::ShlOperator>(&inst) ? 1 : 0;
    orCount += llvm::isa<llvm::BinaryOperator>(&inst) &&
                       inst.getOpcode() == llvm::Instruction::Or
                   ? 1
                   : 0;
  }
  return expect(summary.PhiGroupsCoalesced == 2,
                "loop SCC slice groups were not both coalesced") &&
         expect(summaryPhiCount == 2 && i64PhiCount == 2,
                "loop SCC did not produce two i64 coalesced PHIs") &&
         expect(i56ValueCount == 0,
                "i56 split values survived loop SCC coalescing") &&
         expect(shlCount == 0 && orCount == 0,
                "loop concat shl/or survived SCC coalescing") &&
         verifyOk(module, "module failed verifier after loop SCC coalescing");
}

// 正例 3：一条边来自完整 i64，另一条边只改低 8 位保留高 56 位；
// 混合边必须在对应前驱内 zext+shl+or 拼装，合流后整宽消费。
bool testPhiCoalescingMixedEdge() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-coalesce-mixed", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i56Type = llvm::IntegerType::get(context, 56);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "phi_coalesce_mixed_sink");
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i64Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_mixed", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *full =
      llvm::BasicBlock::Create(context, "full", function);
  llvm::BasicBlock *partial =
      llvm::BasicBlock::Create(context, "partial", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(function->getArg(0), full, partial);

  llvm::IRBuilder<> fullBuilder(full);
  llvm::Value *fullLo =
      fullBuilder.CreateTrunc(function->getArg(1), i8Type, "full.lo");
  llvm::Value *fullShr = fullBuilder.CreateLShr(
      function->getArg(1), llvm::ConstantInt::get(i64Type, 8), "full.shr");
  llvm::Value *fullHi =
      fullBuilder.CreateTrunc(fullShr, i56Type, "full.hi");
  fullBuilder.CreateBr(merge);

  llvm::IRBuilder<> partialBuilder(partial);
  llvm::Value *partialLo =
      partialBuilder.CreateTrunc(function->getArg(2), i8Type, "partial.lo");
  llvm::Value *partialShr = partialBuilder.CreateLShr(
      function->getArg(1), llvm::ConstantInt::get(i64Type, 8), "partial.shr");
  llvm::Value *partialHi =
      partialBuilder.CreateTrunc(partialShr, i56Type, "partial.hi");
  partialBuilder.CreateBr(merge);

  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *loPhi =
      mergeBuilder.CreatePHI(i8Type, 2, "R14.range_summary_ssa");
  llvm::PHINode *hiPhi =
      mergeBuilder.CreatePHI(i56Type, 2, "R14.range_summary_ssa.1");
  loPhi->addIncoming(fullLo, full);
  loPhi->addIncoming(partialLo, partial);
  loPhi->setMetadata("notdec.register.summary_ssa.phi",
                     summaryPhiMetadataWithOffset(context, "R14", 0));
  hiPhi->addIncoming(fullHi, full);
  hiPhi->addIncoming(partialHi, partial);
  hiPhi->setMetadata("notdec.register.summary_ssa.phi",
                     summaryPhiMetadataWithOffset(context, "R14", 8));
  llvm::Value *z0 = mergeBuilder.CreateZExt(loPhi, i64Type, "concat.z0");
  llvm::Value *z1 = mergeBuilder.CreateZExt(hiPhi, i64Type, "concat.z1");
  llvm::Value *sh1 = mergeBuilder.CreateShl(
      z1, llvm::ConstantInt::get(i64Type, 8), "concat.sh");
  auto *root = llvm::cast<llvm::PossiblyDisjointInst>(
      mergeBuilder.CreateOr(z0, sh1, "concat.root"));
  root->setIsDisjoint(true);
  mergeBuilder.CreateStore(root, sink);
  mergeBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::PHINode *widePhi = nullptr;
  unsigned summaryPhiCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
        ++summaryPhiCount;
        if (phi->getType() == i64Type) {
          widePhi = phi;
        }
      }
    }
  }
  llvm::Value *fullIncoming =
      widePhi == nullptr ? nullptr
                         : widePhi->getIncomingValueForBlock(full);
  llvm::Value *partialIncoming =
      widePhi == nullptr ? nullptr
                         : widePhi->getIncomingValueForBlock(partial);
  auto *partialOr = llvm::dyn_cast_or_null<llvm::BinaryOperator>(partialIncoming);
  auto *partialPreserve =
      partialOr == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::BinaryOperator>(partialOr->getOperand(0));
  auto *partialPreserveMask =
      partialPreserve == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ConstantInt>(partialPreserve->getOperand(1));
  auto *partialZext =
      partialOr == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ZExtInst>(partialOr->getOperand(1));
  unsigned remainingLshrCount = 0;
  unsigned remainingI56Count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (binary->getOpcode() == llvm::Instruction::LShr) {
        ++remainingLshrCount;
      }
    }
    if (inst.getType()->isIntegerTy(56)) {
      ++remainingI56Count;
    }
  }
  return expect(summary.PhiGroupsCoalesced == 1,
                "mixed-edge slice group was not coalesced") &&
         expect(summaryPhiCount == 1 &&
                    widePhi != nullptr && widePhi->getParent() == merge,
                "mixed-edge merge did not leave a single i64 PHI") &&
         expect(fullIncoming == function->getArg(1),
                "full i64 predecessor incoming was not forwarded directly") &&
         expect(partialOr != nullptr && partialOr->getParent() == partial &&
                    partialOr->getOpcode() == llvm::Instruction::Or,
                "mixed-edge value was not assembled in its predecessor") &&
         expect(partialPreserve != nullptr &&
                    partialPreserve->getOpcode() == llvm::Instruction::And &&
                    partialPreserve->getOperand(0) == function->getArg(1) &&
                    partialPreserveMask != nullptr &&
                    partialPreserveMask->getZExtValue() == ~0xFFULL,
                "mixed-edge high slice did not preserve the high 56 bits via mask") &&
         expect(partialZext != nullptr &&
                    partialZext->getOperand(0) == partialLo,
                "mixed-edge low slice did not use the updated low byte") &&
         expect(remainingLshrCount == 0 && remainingI56Count == 0,
                "mixed-edge coalescing left dead lshr or i56 slice instructions") &&
         verifyOk(module, "module failed verifier after mixed-edge coalescing");
}

// 负例 1：无整宽拼接消费、无同源整宽入边的独立窄切片不合并。
bool testPhiCoalescingSkipsIndependentNarrowSlices() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-coalesce-independent", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *sink0 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "independent_sink0");
  auto *sink1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "independent_sink1");
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i8Type, i8Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_independent", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(function->getArg(0), left, right);

  llvm::IRBuilder<> leftBuilder(left);
  llvm::Value *left0 = leftBuilder.CreateAdd(
      function->getArg(1), llvm::ConstantInt::get(i8Type, 1), "left.0");
  llvm::Value *left1 = leftBuilder.CreateAdd(
      function->getArg(2), llvm::ConstantInt::get(i8Type, 2), "left.1");
  leftBuilder.CreateBr(merge);

  llvm::IRBuilder<> rightBuilder(right);
  llvm::Value *right0 = rightBuilder.CreateSub(
      function->getArg(1), llvm::ConstantInt::get(i8Type, 1), "right.0");
  llvm::Value *right1 = rightBuilder.CreateSub(
      function->getArg(2), llvm::ConstantInt::get(i8Type, 2), "right.1");
  rightBuilder.CreateBr(merge);

  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *p0 =
      mergeBuilder.CreatePHI(i8Type, 2, "R9.range_summary_ssa");
  llvm::PHINode *p1 =
      mergeBuilder.CreatePHI(i8Type, 2, "R9.range_summary_ssa.1");
  p0->addIncoming(left0, left);
  p0->addIncoming(right0, right);
  p0->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "R9", 0));
  p1->addIncoming(left1, left);
  p1->addIncoming(right1, right);
  p1->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "R9", 8));
  mergeBuilder.CreateStore(p0, sink0);
  mergeBuilder.CreateStore(p1, sink1);
  mergeBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned summaryPhiCount = 0;
  unsigned coalescedCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
        ++summaryPhiCount;
        if (phi->getName().contains("coalesced_ssa")) {
          ++coalescedCount;
        }
      }
    }
  }
  return expect(summary.PhiGroupsCoalesced == 0,
                "independent narrow slices must not be coalesced") &&
         expect(summaryPhiCount == 2 && coalescedCount == 0,
                "independent narrow slice PHIs were modified") &&
         verifyOk(module,
                  "module failed verifier after independent narrow skip");
}

// 负例 2：总宽 128 位（>64）的切片组即使有同源整宽入边也不合并。
bool testPhiCoalescingSkipsOver64BitSlices() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-coalesce-over64", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *i128Type = llvm::IntegerType::get(context, 128);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "over64_sink");
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i128Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_over64", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(function->getArg(0), left, right);

  auto emitSlices = [&](llvm::BasicBlock *block, const char *prefix) {
    llvm::IRBuilder<> builder(block);
    llvm::Value *lo = builder.CreateTrunc(
        function->getArg(1), i64Type, (std::string(prefix) + ".lo").c_str());
    llvm::Value *shr = builder.CreateLShr(
        function->getArg(1), llvm::ConstantInt::get(i128Type, 64),
        (std::string(prefix) + ".shr").c_str());
    llvm::Value *hi = builder.CreateTrunc(
        shr, i64Type, (std::string(prefix) + ".hi").c_str());
    builder.CreateBr(merge);
    return std::pair<llvm::Value *, llvm::Value *>(lo, hi);
  };
  auto leftSlices = emitSlices(left, "left");
  auto rightSlices = emitSlices(right, "right");

  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *p0 =
      mergeBuilder.CreatePHI(i64Type, 2, "RAX.range_summary_ssa");
  llvm::PHINode *p1 =
      mergeBuilder.CreatePHI(i64Type, 2, "RAX.range_summary_ssa.1");
  p0->addIncoming(leftSlices.first, left);
  p0->addIncoming(rightSlices.first, right);
  p0->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RAX", 0));
  p1->addIncoming(leftSlices.second, left);
  p1->addIncoming(rightSlices.second, right);
  p1->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RAX", 64));
  mergeBuilder.CreateStore(p0, sink);
  mergeBuilder.CreateStore(p1, sink);
  mergeBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned summaryPhiCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
        ++summaryPhiCount;
      }
    }
  }
  return expect(summary.PhiGroupsCoalesced == 0,
                "over-64-bit slice group must not be coalesced") &&
         expect(summaryPhiCount == 2,
                "over-64-bit slice PHIs were modified") &&
         verifyOk(module, "module failed verifier after over-64-bit skip");
}

// 正例 1：常量 offset `SF ^ OF`（echo 形态：`add %x, -2` + `sgt -2147483647`）
// 折叠为 `icmp sge i32 %x, 2`，并清理死 `add` 与旧比较。
bool testSignedComparisonFlagsFoldsConstantEchoShape() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-signed-cmp-const", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *functionType = llvm::FunctionType::get(i1Type, {i32Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "signed_cmp_const_echo", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *diff = builder.CreateAdd(
      x, llvm::ConstantInt::getSigned(i32Type, -2), "diff");
  llvm::Value *sf = builder.CreateICmpSLT(
      diff, llvm::ConstantInt::get(i32Type, 0), "sf");
  llvm::Value *of = builder.CreateICmpSGT(
      x, llvm::ConstantInt::getSigned(i32Type, -2147483647), "of");
  llvm::Value *root = builder.CreateXor(sf, of, "flags");
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::ICmpInst *folded = nullptr;
  unsigned instructionCount = 0;
  unsigned xorCount = 0;
  unsigned addCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    ++instructionCount;
    if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
      folded = cmp;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (binary->getOpcode() == llvm::Instruction::Xor) {
        ++xorCount;
      }
      if (binary->getOpcode() == llvm::Instruction::Add) {
        ++addCount;
      }
    }
  }
  return expect(summary.SignedComparisonFlagsFolded == 1,
                "constant SF^OF was not counted as folded") &&
         expect(instructionCount == 2 && xorCount == 0 && addCount == 0,
                "dead add/old comparisons survived after SF^OF fold") &&
         expect(folded != nullptr &&
                    folded->getPredicate() == llvm::CmpInst::ICMP_SGE,
                "constant SF^OF did not fold to icmp sge") &&
         expect(folded != nullptr && folded->getOperand(0) == x &&
                    folded->getOperand(1) ==
                        llvm::ConstantInt::get(i32Type, 2),
                "folded constant compare operands are wrong") &&
         expect(function->getEntryBlock().getTerminator()->getOperand(0) ==
                    folded,
                "folded comparison is not the returned value") &&
         verifyOk(module, "module failed verifier after constant SF^OF fold");
}

// 正例 2：`C = 1` 特例 `eq SMIN` + `or ZF`（echo `bb_2517` 形态），
// 先折 `SF ^ OF`，再折 `or (icmp eq diff, 0), (icmp slt x, 1)` 为
// `icmp sle i32 %x, 1`。
bool testSignedComparisonFlagsFoldsOrZeroTestEchoBb2517() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-signed-cmp-or", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *functionType = llvm::FunctionType::get(i1Type, {i32Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "signed_cmp_echo_bb2517", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *diff = builder.CreateAdd(
      x, llvm::ConstantInt::getSigned(i32Type, -1), "diff");
  llvm::Value *eqDiffZero = builder.CreateICmpEQ(
      diff, llvm::ConstantInt::get(i32Type, 0), "eq.diff.zero");
  llvm::Value *sf = builder.CreateICmpSLT(
      diff, llvm::ConstantInt::get(i32Type, 0), "sf");
  llvm::Value *of = builder.CreateICmpEQ(
      x, llvm::ConstantInt::getSigned(i32Type, -2147483648), "of");
  llvm::Value *root = builder.CreateXor(sf, of, "flags");
  root = builder.CreateOr(eqDiffZero, root, "zf.or.flags");
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::ICmpInst *folded = nullptr;
  unsigned instructionCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    ++instructionCount;
    if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
      folded = cmp;
    }
  }
  return expect(summary.SignedComparisonFlagsFolded == 2,
                "SF^OF plus or-ZF should count as two folds") &&
         expect(instructionCount == 2,
                "dead add/or/xor/old comparisons were not cleaned up") &&
         expect(folded != nullptr &&
                    folded->getPredicate() == llvm::CmpInst::ICMP_SLE &&
                    folded->getOperand(0) == x &&
                    folded->getOperand(1) ==
                        llvm::ConstantInt::get(i32Type, 1),
                "or (eq diff, 0) with slt did not fold to icmp sle x, 1") &&
         verifyOk(module, "module failed verifier after or-ZF fold");
}

// 正例 3：非常量 `sub` + `llvm.ssub.with.overflow`（wc 形态），覆盖
// `SF ^ OF` -> slt、`(!SF) ^ OF` -> sge、以及 icmp eq/ne i1 与
// `xor i1 ..., true` 取反，并验证死的 ssub.with.overflow 调用被清理。
bool testSignedComparisonFlagsFoldsNonConstantSub() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-signed-cmp-nonconst", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Function *intrinsic = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::ssub_with_overflow, {i32Type});
  auto *functionType =
      llvm::FunctionType::get(i1Type, {i32Type, i32Type}, false);

  auto *xorFunction = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "signed_cmp_nonconst_xor", module);
  llvm::BasicBlock *xorEntry =
      llvm::BasicBlock::Create(context, "entry", xorFunction);
  {
    llvm::IRBuilder<> builder(xorEntry);
    llvm::Value *a = xorFunction->getArg(0);
    llvm::Value *b = xorFunction->getArg(1);
    llvm::Value *overflow =
        builder.CreateCall(intrinsic, {a, b}, "ssub.ovf");
    llvm::Value *of =
        builder.CreateExtractValue(overflow, 1, "of");
    llvm::Value *diff = builder.CreateSub(a, b, "diff");
    llvm::Value *sf = builder.CreateICmpSLT(
        diff, llvm::ConstantInt::get(i32Type, 0), "sf");
    builder.CreateRet(builder.CreateXor(sf, of, "flags"));
  }

  auto *notSfFunction = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "signed_cmp_nonconst_not_sf", module);
  llvm::BasicBlock *notSfEntry =
      llvm::BasicBlock::Create(context, "entry", notSfFunction);
  {
    llvm::IRBuilder<> builder(notSfEntry);
    llvm::Value *a = notSfFunction->getArg(0);
    llvm::Value *b = notSfFunction->getArg(1);
    llvm::Value *overflow =
        builder.CreateCall(intrinsic, {a, b}, "ssub.ovf");
    llvm::Value *of =
        builder.CreateExtractValue(overflow, 1, "of");
    llvm::Value *diff = builder.CreateSub(a, b, "diff");
    llvm::Value *notSf = builder.CreateICmpSGT(
        diff, llvm::ConstantInt::getSigned(i32Type, -1), "not.sf");
    builder.CreateRet(builder.CreateXor(notSf, of, "flags"));
  }

  auto *eqNotOfFunction = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "signed_cmp_nonconst_eq_not_of", module);
  llvm::BasicBlock *eqNotOfEntry =
      llvm::BasicBlock::Create(context, "entry", eqNotOfFunction);
  {
    llvm::IRBuilder<> builder(eqNotOfEntry);
    llvm::Value *a = eqNotOfFunction->getArg(0);
    llvm::Value *b = eqNotOfFunction->getArg(1);
    llvm::Value *overflow =
        builder.CreateCall(intrinsic, {a, b}, "ssub.ovf");
    llvm::Value *of =
        builder.CreateExtractValue(overflow, 1, "of");
    llvm::Value *notOf = builder.CreateXor(
        of, llvm::ConstantInt::getTrue(context), "not.of");
    llvm::Value *diff = builder.CreateSub(a, b, "diff");
    llvm::Value *sf = builder.CreateICmpSLT(
        diff, llvm::ConstantInt::get(i32Type, 0), "sf");
    builder.CreateRet(builder.CreateICmpEQ(sf, notOf, "eq.flags"));
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  auto checkFolded = [&](llvm::Function *function,
                         llvm::CmpInst::Predicate expectedPredicate,
                         const char *name) {
    llvm::ICmpInst *folded = nullptr;
    unsigned instructionCount = 0;
    unsigned callCount = 0;
    unsigned xorCount = 0;
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      ++instructionCount;
      if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
        folded = cmp;
      }
      callCount += llvm::isa<llvm::CallInst>(&inst) ? 1 : 0;
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
        xorCount +=
            binary->getOpcode() == llvm::Instruction::Xor ? 1 : 0;
      }
    }
    return expect(instructionCount == 2 && callCount == 0 && xorCount == 0,
                  "dead ssub.with.overflow/sub chain was not cleaned up") &&
           expect(folded != nullptr &&
                      folded->getPredicate() == expectedPredicate &&
                      folded->getOperand(0) == function->getArg(0) &&
                      folded->getOperand(1) == function->getArg(1),
                  name);
  };
  return expect(summary.SignedComparisonFlagsFolded == 3,
                "non-constant SF^OF folds were not all counted") &&
         checkFolded(xorFunction, llvm::CmpInst::ICMP_SLT,
                     "SF^OF over non-constant sub did not fold to slt") &&
         checkFolded(notSfFunction, llvm::CmpInst::ICMP_SGE,
                     "(!SF)^OF over non-constant sub did not fold to sge") &&
         checkFolded(eqNotOfFunction, llvm::CmpInst::ICMP_SLT,
                     "icmp eq SF, !OF did not fold to slt") &&
         verifyOk(module, "module failed verifier after non-constant fold");
}

// 正例 4：i8 高偏移常量 `C = 125`（wc `bb_6eee` 形态）：
// `add i8 %x, -125` + `sgt i8 %x, -4` 折叠为 `icmp sge i8 %x, 125`。
bool testSignedComparisonFlagsFoldsNegativeI8Constant() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-signed-cmp-i8", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *functionType = llvm::FunctionType::get(i1Type, {i8Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "signed_cmp_i8_125", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *diff = builder.CreateAdd(
      x, llvm::ConstantInt::getSigned(i8Type, -125), "diff");
  llvm::Value *sf = builder.CreateICmpSLT(
      diff, llvm::ConstantInt::get(i8Type, 0), "sf");
  llvm::Value *of = builder.CreateICmpSGT(
      x, llvm::ConstantInt::getSigned(i8Type, -4), "of");
  llvm::Value *root = builder.CreateXor(sf, of, "flags");
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::ICmpInst *folded = nullptr;
  unsigned instructionCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    ++instructionCount;
    if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
      folded = cmp;
    }
  }
  return expect(summary.SignedComparisonFlagsFolded == 1,
                "i8 constant SF^OF was not counted as folded") &&
         expect(instructionCount == 2,
                "dead i8 add/old comparisons were not cleaned up") &&
         expect(folded != nullptr &&
                    folded->getPredicate() == llvm::CmpInst::ICMP_SGE &&
                    folded->getOperand(0) == x &&
                    folded->getOperand(1) ==
                        llvm::ConstantInt::get(i8Type, 125),
                "i8 C=125 SF^OF did not fold to icmp sge x, 125") &&
         verifyOk(module, "module failed verifier after i8 constant fold");
}

// 负例 1：错误偏移常量（边界差 1）不得折叠。
bool testSignedComparisonFlagsSkipsWrongOffsetConstant() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-signed-cmp-negative", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *functionType = llvm::FunctionType::get(i1Type, {i32Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "signed_cmp_wrong_offset", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *x = function->getArg(0);
  llvm::Value *diff = builder.CreateAdd(
      x, llvm::ConstantInt::getSigned(i32Type, -2), "diff");
  llvm::Value *sf = builder.CreateICmpSLT(
      diff, llvm::ConstantInt::get(i32Type, 0), "sf");
  llvm::Value *of = builder.CreateICmpSGT(
      x, llvm::ConstantInt::getSigned(i32Type, -2147483646), "of");
  llvm::Value *root = builder.CreateXor(sf, of, "flags");
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned instructionCount = 0;
  unsigned xorCount = 0;
  unsigned addCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    ++instructionCount;
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (binary->getOpcode() == llvm::Instruction::Xor) {
        ++xorCount;
      }
      if (binary->getOpcode() == llvm::Instruction::Add) {
        ++addCount;
      }
    }
  }
  return expect(summary.SignedComparisonFlagsFolded == 0,
                "wrong offset constant SF^OF must not fold") &&
         expect(instructionCount == 5 && xorCount == 1 && addCount == 1,
                "wrong offset constant IR was modified") &&
         expect(function->getEntryBlock().getTerminator()->getOperand(0) ==
                    root,
                "wrong offset constant xor was replaced") &&
         verifyOk(module, "module failed verifier after negative SF^OF test");
}

// 正例 5：常量 ptrtoint 低 8 位 zext + 高 56 位 `and -256` 拆拼
// （echo/sort 形态）折叠回 `ptrtoint (ptr @G to i64)`。
bool testSplitPtrToIntFoldsLow8High56() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-split-low8", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *global = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "ptr_split_global");
  auto *functionType = llvm::FunctionType::get(i64Type, {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "ptr_split_low8",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<llvm::NoFolder> builder(entry);
  llvm::Value *lo = builder.CreateZExt(
      llvm::ConstantExpr::getPtrToInt(global, i8Type), i64Type, "lo");
  llvm::Value *hi = builder.CreateAnd(
      llvm::ConstantExpr::getPtrToInt(global, i64Type),
      llvm::ConstantInt::getSigned(i64Type, -256), "hi");
  llvm::Value *full = builder.CreateOr(hi, lo, "full", true);
  builder.CreateRet(full);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned instructionCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    ++instructionCount;
  }
  return expect(summary.SplitPtrToIntFolded == 1,
                "low8/high56 ptrtoint split was not counted as folded") &&
         expect(instructionCount == 1,
                "dead and/zext/or chain survived after ptrtoint fold") &&
         expect(isPtrToIntConstantOf(
                    function->getEntryBlock().getTerminator()->getOperand(0),
                    global, i64Type),
                "low8/high56 split did not fold to ptrtoint @G to i64") &&
         verifyOk(module, "module failed verifier after low8 ptrtoint fold");
}

// 正例 6：低 32 位 + 高 32 位 `and -4294967296`，以及 3 片
// `i8 + i24 + i32`（含 lshr/trunc/zext/shl）拆拼均折叠为 ptrtoint。
bool testSplitPtrToIntFoldsHalvesAndThreeSlices() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-split-halves", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *global = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "ptr_split_global");
  auto *functionType = llvm::FunctionType::get(i64Type, {}, false);

  auto *halvesFunction = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "ptr_split_halves",
      module);
  llvm::BasicBlock *halvesEntry =
      llvm::BasicBlock::Create(context, "entry", halvesFunction);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(halvesEntry);
    llvm::Value *lo = builder.CreateZExt(
        llvm::ConstantExpr::getPtrToInt(global, i32Type), i64Type, "lo");
    llvm::Value *hi = builder.CreateAnd(
        llvm::ConstantExpr::getPtrToInt(global, i64Type),
        llvm::ConstantInt::getSigned(i64Type, -4294967296LL), "hi");
    builder.CreateRet(builder.CreateOr(hi, lo, "full", true));
  }

  auto *threeSliceFunction = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "ptr_split_three",
      module);
  llvm::BasicBlock *threeSliceEntry =
      llvm::BasicBlock::Create(context, "entry", threeSliceFunction);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(threeSliceEntry);
    llvm::Value *ptrToInt64 =
        llvm::ConstantExpr::getPtrToInt(global, i64Type);
    llvm::Value *lo = builder.CreateZExt(
        llvm::ConstantExpr::getPtrToInt(global, i8Type), i64Type, "lo");
    llvm::Value *midShifted = builder.CreateLShr(
        ptrToInt64, llvm::ConstantInt::get(i64Type, 8), "mid.shr");
    llvm::Value *midTrunc =
        builder.CreateTrunc(midShifted, i24Type, "mid.trunc");
    llvm::Value *midZext = builder.CreateZExt(midTrunc, i64Type, "mid.zext");
    llvm::Value *midShl =
        builder.CreateShl(midZext, llvm::ConstantInt::get(i64Type, 8),
                          "mid.shl");
    llvm::Value *lowOr = builder.CreateOr(lo, midShl, "low.or", true);
    llvm::Value *hiShifted = builder.CreateLShr(
        ptrToInt64, llvm::ConstantInt::get(i64Type, 32), "hi.shr");
    llvm::Value *hiTrunc =
        builder.CreateTrunc(hiShifted, i32Type, "hi.trunc");
    llvm::Value *hiZext = builder.CreateZExt(hiTrunc, i64Type, "hi.zext");
    llvm::Value *hiShl =
        builder.CreateShl(hiZext, llvm::ConstantInt::get(i64Type, 32),
                          "hi.shl");
    builder.CreateRet(builder.CreateOr(lowOr, hiShl, "full", true));
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  auto checkFolded = [&](llvm::Function *function, const char *message) {
    unsigned instructionCount = 0;
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      ++instructionCount;
    }
    return expect(instructionCount == 1,
                  "dead split ptrtoint instructions were not cleaned up") &&
           expect(isPtrToIntConstantOf(
                      function->getEntryBlock().getTerminator()->getOperand(0),
                      global, i64Type),
                  message);
  };
  return expect(summary.SplitPtrToIntFolded == 2,
                "half and three-slice ptrtoint splits were not both counted") &&
         checkFolded(halvesFunction,
                     "low32/high32 ptrtoint split did not fold to ptrtoint") &&
         checkFolded(threeSliceFunction,
                     "i8+i24+i32 ptrtoint split did not fold to ptrtoint") &&
         verifyOk(module, "module failed verifier after split ptrtoint folds");
}

// 负例 2：不同全局符号混合，或掩码未全覆盖（`and -512` + `zext i8`
// 缺 bit 8）均不得折叠。
bool testSplitPtrToIntSkipsMixedGlobalsAndIncompleteMask() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-ptr-split-negative", context);
  module.setDataLayout("e-p:64:64:64");
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *global1 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "ptr_split_g1");
  auto *global2 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "ptr_split_g2");
  auto *functionType = llvm::FunctionType::get(i64Type, {}, false);

  auto *mixedFunction = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, "ptr_split_mixed",
      module);
  llvm::BasicBlock *mixedEntry =
      llvm::BasicBlock::Create(context, "entry", mixedFunction);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(mixedEntry);
    llvm::Value *hi = builder.CreateAnd(
        llvm::ConstantExpr::getPtrToInt(global1, i64Type),
        llvm::ConstantInt::getSigned(i64Type, -256), "hi");
    llvm::Value *lo = builder.CreateZExt(
        llvm::ConstantExpr::getPtrToInt(global2, i8Type), i64Type, "lo");
    builder.CreateRet(builder.CreateOr(hi, lo, "full", true));
  }

  auto *incompleteFunction = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "ptr_split_incomplete", module);
  llvm::BasicBlock *incompleteEntry =
      llvm::BasicBlock::Create(context, "entry", incompleteFunction);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(incompleteEntry);
    llvm::Value *hi = builder.CreateAnd(
        llvm::ConstantExpr::getPtrToInt(global1, i64Type),
        llvm::ConstantInt::getSigned(i64Type, -512), "hi");
    llvm::Value *lo = builder.CreateZExt(
        llvm::ConstantExpr::getPtrToInt(global1, i8Type), i64Type, "lo");
    builder.CreateRet(builder.CreateOr(hi, lo, "full", true));
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  auto checkUnfolded = [&](llvm::Function *function) {
    unsigned instructionCount = 0;
    unsigned orCount = 0;
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      ++instructionCount;
      auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
      if (binary != nullptr &&
          binary->getOpcode() == llvm::Instruction::Or) {
        ++orCount;
      }
    }
    return instructionCount == 4 && orCount == 1;
  };
  return expect(summary.SplitPtrToIntFolded == 0,
                "mixed/incomplete ptrtoint splits must not fold") &&
         expect(checkUnfolded(mixedFunction) &&
                    checkUnfolded(incompleteFunction),
                "mixed/incomplete ptrtoint ORs were modified") &&
         verifyOk(module,
                  "module failed verifier after negative ptrtoint split test");
}

unsigned countIntegerWidthValues(llvm::Function &function,
                                 unsigned wantedWidth) {
  auto matches = [&](llvm::Type *type) {
    auto *intType = llvm::dyn_cast<llvm::IntegerType>(type);
    return intType != nullptr && intType->getBitWidth() == wantedWidth;
  };
  unsigned count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (matches(inst.getType())) {
      ++count;
    }
    for (llvm::Value *operand : inst.operands()) {
      if (matches(operand->getType())) {
        ++count;
      }
    }
  }
  return count;
}

// 正例：i8 + i24 + i32 位段都从同一 i64 源经标准 trunc/lshr 提取后，
// `or disjoint` 拼装应还原为源值本身。
bool testBitSliceAssembliesFoldCommonExtractSource() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-bit-slice-common-extract", context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType = llvm::FunctionType::get(i64Type, {i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "bit_slice_common_extract", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<llvm::NoFolder> builder(entry);
  llvm::Value *source = function->getArg(0);
  llvm::Value *lo = builder.CreateTrunc(source, i8Type, "lo");
  llvm::Value *shr8 = builder.CreateLShr(
      source, llvm::ConstantInt::get(i64Type, 8), "shr8");
  llvm::Value *mid = builder.CreateTrunc(shr8, i24Type, "mid");
  llvm::Value *shr32 = builder.CreateLShr(
      source, llvm::ConstantInt::get(i64Type, 32), "shr32");
  llvm::Value *hi = builder.CreateTrunc(shr32, i32Type, "hi");
  llvm::Value *zlo = builder.CreateZExt(lo, i64Type, "zlo");
  llvm::Value *zmid = builder.CreateZExt(mid, i64Type, "zmid");
  llvm::Value *shmid = builder.CreateShl(
      zmid, llvm::ConstantInt::get(i64Type, 8), "shmid");
  llvm::Value *lowOr = builder.CreateOr(zlo, shmid, "low.or", true);
  llvm::Value *zhi = builder.CreateZExt(hi, i64Type, "zhi");
  llvm::Value *shhi = builder.CreateShl(
      zhi, llvm::ConstantInt::get(i64Type, 32), "shhi");
  llvm::Value *root = builder.CreateOr(lowOr, shhi, "full", true);
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  bool folded = false;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
      folded = ret->getReturnValue() == source;
    }
  }
  return expect(summary.BitSliceAssembliesFolded >= 1,
                "common-extract reassembly was not folded") &&
         expect(folded,
                "common-extract reassembly did not fold to source value") &&
         expect(function->getEntryBlock().size() == 1,
                "dead slice assembly chain survived after folding") &&
         verifyOk(module,
                  "module failed verifier after common-extract reassembly");
}

// 正例：`zext i8 x` + 符号位填充片段拼回 `shl (sext i8 x to i64), 1`。
bool testBitSliceAssembliesFoldShiftedSignExtension() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-bit-slice-sign-ext", context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType = llvm::FunctionType::get(i64Type, {i8Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "bit_slice_sign_ext", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<llvm::NoFolder> builder(entry);
  llvm::Value *source = function->getArg(0);
  llvm::Value *sign = builder.CreateAShr(
      source, llvm::ConstantInt::get(i8Type, 7), "sign");
  llvm::Value *sext16 = builder.CreateSExt(sign, i16Type, "sext16");
  llvm::Value *sext32 = builder.CreateSExt(sign, i32Type, "sext32");
  llvm::Value *zextSource =
      builder.CreateZExt(source, i64Type, "zsource");
  llvm::Value *zextSign = builder.CreateZExt(sign, i64Type, "zsign");
  llvm::Value *zext16 = builder.CreateZExt(sext16, i64Type, "z16");
  llvm::Value *zext32 = builder.CreateZExt(sext32, i64Type, "z32");
  llvm::Value *part0 = builder.CreateShl(
      zextSource, llvm::ConstantInt::get(i64Type, 1), "p0");
  llvm::Value *part1 = builder.CreateShl(
      zextSign, llvm::ConstantInt::get(i64Type, 9), "p1");
  llvm::Value *part2 = builder.CreateShl(
      zext16, llvm::ConstantInt::get(i64Type, 17), "p2");
  llvm::Value *part3 = builder.CreateShl(
      zext32, llvm::ConstantInt::get(i64Type, 33), "p3");
  llvm::Value *or01 = builder.CreateOr(part1, part0, "or01", true);
  llvm::Value *or012 = builder.CreateOr(part2, or01, "or012", true);
  llvm::Value *root = builder.CreateOr(part3, or012, "full", true);
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::ShlOperator *shift = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
      shift = llvm::dyn_cast_or_null<llvm::ShlOperator>(
          ret->getReturnValue());
    }
  }
  auto *sext =
      shift == nullptr ? nullptr
                       : llvm::dyn_cast<llvm::SExtInst>(shift->getOperand(0));
  auto *shiftAmount =
      shift == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ConstantInt>(shift->getOperand(1));
  return expect(summary.BitSliceAssembliesFolded >= 1,
                "sign-extension slice assembly was not folded") &&
         expect(sext != nullptr && sext->getOperand(0) == source,
                "sign-extension assembly did not fold to sext source") &&
         expect(shiftAmount != nullptr &&
                    shiftAmount->getValue().getZExtValue() == 1,
                "shifted sign-extension assembly lost its shift amount") &&
         verifyOk(module,
                  "module failed verifier after sign-extension fold");
}

// 正例：相邻 i8 + i56 位段 select 合并为单个 i64 select，拼装侧同步折叠。
bool testBitSliceSelectsCoalesceAndFold() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-bit-slice-select", context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i56Type = llvm::IntegerType::get(context, 56);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType =
      llvm::FunctionType::get(i64Type, {i1Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "bit_slice_select", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<llvm::NoFolder> builder(entry);
  llvm::Value *condition = function->getArg(0);
  llvm::Value *source = function->getArg(1);
  llvm::Value *lo = builder.CreateTrunc(source, i8Type, "lo");
  llvm::Value *shr = builder.CreateLShr(
      source, llvm::ConstantInt::get(i64Type, 8), "shr");
  llvm::Value *hi = builder.CreateTrunc(shr, i56Type, "hi");
  llvm::Value *loSelect = builder.CreateSelect(
      condition, llvm::ConstantInt::get(i8Type, 10), lo, "lo.select");
  llvm::Value *hiSelect = builder.CreateSelect(
      condition, llvm::ConstantInt::get(i56Type, 97), hi, "hi.select");
  llvm::Value *zlo = builder.CreateZExt(loSelect, i64Type, "zlo");
  llvm::Value *zhi = builder.CreateZExt(hiSelect, i64Type, "zhi");
  llvm::Value *shifted = builder.CreateShl(
      zhi, llvm::ConstantInt::get(i64Type, 8), "shifted");
  llvm::Value *root =
      builder.CreateOr(shifted, zlo, "full", true);
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::SelectInst *wideSelect = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
      wideSelect =
          llvm::dyn_cast_or_null<llvm::SelectInst>(ret->getReturnValue());
    }
  }
  auto *trueValue =
      wideSelect == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ConstantInt>(wideSelect->getTrueValue());
  return expect(summary.BitSliceSelectsCoalesced >= 1,
                "i8+i56 selects were not coalesced") &&
         expect(summary.BitSliceAssembliesFolded >= 1,
                "select slice reassembly was not folded") &&
         expect(wideSelect != nullptr &&
                    wideSelect->getCondition() == condition &&
                    wideSelect->getFalseValue() == source,
                "coalesced i64 select has wrong inputs") &&
         expect(trueValue != nullptr &&
                    trueValue->getValue().getZExtValue() == 24842,
                "coalesced i64 select constant is wrong") &&
         expect(countIntegerWidthValues(*function, 24) == 0 &&
                    countIntegerWidthValues(*function, 56) == 0,
                "sub-register select slices survived coalescing") &&
         verifyOk(module,
                  "module failed verifier after slice select coalescing");
}

// 回归：合并的多个 select 共享同一切片指令作为 true/false 操作数时，该指令会
// 被多次记录到 deadOperands；第一份句柄删除指令后，后续 WeakTrackingVH 变成
// nullptr，清理循环必须安全跳过而不能解引用空值。
bool testBitSliceSelectsSharedDeadOperandDoesNotCrash() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-bit-slice-select-dead-operand", context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i56Type = llvm::IntegerType::get(context, 56);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *functionType =
      llvm::FunctionType::get(i64Type, {i1Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "bit_slice_select_dead_operand", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<llvm::NoFolder> builder(entry);
  llvm::Value *condition = function->getArg(0);
  llvm::Value *source = function->getArg(1);
  llvm::Value *lo = builder.CreateTrunc(source, i8Type, "lo");
  llvm::Value *shr = builder.CreateLShr(
      source, llvm::ConstantInt::get(i64Type, 8), "shr");
  llvm::Value *hi = builder.CreateTrunc(shr, i56Type, "hi");
  llvm::Value *loSelect =
      builder.CreateSelect(condition, lo, lo, "lo.select");
  llvm::Value *hiSelect =
      builder.CreateSelect(condition, hi, hi, "hi.select");
  llvm::Value *zlo = builder.CreateZExt(loSelect, i64Type, "zlo");
  llvm::Value *zhi = builder.CreateZExt(hiSelect, i64Type, "zhi");
  llvm::Value *shifted = builder.CreateShl(
      zhi, llvm::ConstantInt::get(i64Type, 8), "shifted");
  llvm::Value *root = builder.CreateOr(shifted, zlo, "full", true);
  builder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  return expect(summary.BitSliceSelectsCoalesced >= 1,
                "shared-operand slice selects were not coalesced") &&
         verifyOk(module,
                  "module failed verifier after shared-operand coalescing");
}

// 正例：LLVM 拆分出来的无 metadata i8/i24/i32 切片 PHI 也能还原为宽 PHI。
bool testUnannotatedSlicePhisCoalesceAndFold() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-bit-slice-phi", context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  struct Slices {
    llvm::Value *Lo = nullptr;
    llvm::Value *Mid = nullptr;
    llvm::Value *Hi = nullptr;
  };
  auto *functionType = llvm::FunctionType::get(
      i64Type, {i1Type, i64Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "bit_slice_phi", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);
  {
    llvm::IRBuilder<> builder(entry);
    builder.CreateCondBr(function->getArg(0), left, right);
  }
  auto emitSlices = [&](llvm::BasicBlock *block, llvm::Value *source,
                        const char *prefix) {
    llvm::IRBuilder<> builder(block);
    Slices slices;
    slices.Lo = builder.CreateTrunc(
        source, i8Type, (std::string(prefix) + ".lo").c_str());
    llvm::Value *shr8 = builder.CreateLShr(
        source, llvm::ConstantInt::get(i64Type, 8),
        (std::string(prefix) + ".shr8").c_str());
    slices.Mid = builder.CreateTrunc(
        shr8, i24Type, (std::string(prefix) + ".mid").c_str());
    llvm::Value *shr32 = builder.CreateLShr(
        source, llvm::ConstantInt::get(i64Type, 32),
        (std::string(prefix) + ".shr32").c_str());
    slices.Hi = builder.CreateTrunc(
        shr32, i32Type, (std::string(prefix) + ".hi").c_str());
    builder.CreateBr(merge);
    return slices;
  };
  Slices leftSlices = emitSlices(left, function->getArg(1), "left");
  Slices rightSlices = emitSlices(right, function->getArg(2), "right");
  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *loPhi =
      mergeBuilder.CreatePHI(i8Type, 2, "RAX.range_summary_ssa.off0");
  llvm::PHINode *midPhi =
      mergeBuilder.CreatePHI(i24Type, 2, "RAX.range_summary_ssa.off8");
  llvm::PHINode *hiPhi =
      mergeBuilder.CreatePHI(i32Type, 2, "RAX.range_summary_ssa.off32");
  loPhi->addIncoming(leftSlices.Lo, left);
  loPhi->addIncoming(rightSlices.Lo, right);
  midPhi->addIncoming(leftSlices.Mid, left);
  midPhi->addIncoming(rightSlices.Mid, right);
  hiPhi->addIncoming(leftSlices.Hi, left);
  hiPhi->addIncoming(rightSlices.Hi, right);
  llvm::Value *zlo = mergeBuilder.CreateZExt(loPhi, i64Type, "zlo");
  llvm::Value *zmid = mergeBuilder.CreateZExt(midPhi, i64Type, "zmid");
  llvm::Value *shmid = mergeBuilder.CreateShl(
      zmid, llvm::ConstantInt::get(i64Type, 8), "shmid");
  llvm::Value *lowOr = mergeBuilder.CreateOr(zlo, shmid, "low.or", true);
  llvm::Value *zhi = mergeBuilder.CreateZExt(hiPhi, i64Type, "zhi");
  llvm::Value *shhi = mergeBuilder.CreateShl(
      zhi, llvm::ConstantInt::get(i64Type, 32), "shhi");
  llvm::Value *root =
      mergeBuilder.CreateOr(lowOr, shhi, "full", true);
  mergeBuilder.CreateRet(root);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  llvm::PHINode *widePhi = nullptr;
  llvm::Value *returned = nullptr;
  unsigned phiCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      ++phiCount;
      if (phi->getType() == i64Type) {
        widePhi = phi;
      }
    }
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
      returned = ret->getReturnValue();
    }
  }
  return expect(summary.PhiGroupsCoalesced >= 1,
                "unannotated slice PHIs were not coalesced") &&
         expect(phiCount == 1 && widePhi != nullptr &&
                    widePhi->getParent() == merge &&
                    returned == widePhi,
                "unannotated slice PHIs did not become one wide PHI") &&
         expect(countIntegerWidthValues(*function, 24) == 0,
                "i24 slice PHI survived unannotated coalescing") &&
         verifyOk(module,
                  "module failed verifier after unannotated slice phi test");
}

// 负例：不同来源、非连续/重叠位段、非零高位常量都不能折叠。
bool testBitSliceFoldSkipsUnsoundCases() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-bit-slice-negative", context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);

  auto makeFunction = [&](const char *name, bool twoArgs) {
    auto *type = llvm::FunctionType::get(
        i64Type, twoArgs ? std::vector<llvm::Type *>{i64Type, i64Type}
                         : std::vector<llvm::Type *>{i64Type},
        false);
    llvm::Function *function = llvm::Function::Create(
        type, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock::Create(context, "entry", function);
    return function;
  };
  auto hasReturnedOr = [](llvm::Function *function) {
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
        auto *binary =
            llvm::dyn_cast_or_null<llvm::BinaryOperator>(
                ret->getReturnValue());
        return binary != nullptr &&
               binary->getOpcode() == llvm::Instruction::Or;
      }
    }
    return false;
  };

  // 1) 不同来源混拼。
  llvm::Function *mismatchFunction =
      makeFunction("bit_slice_mismatch", true);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(
        &mismatchFunction->getEntryBlock());
    llvm::Value *x = mismatchFunction->getArg(0);
    llvm::Value *y = mismatchFunction->getArg(1);
    llvm::Value *lo = builder.CreateTrunc(x, i8Type, "lo");
    llvm::Value *shr8 = builder.CreateLShr(
        y, llvm::ConstantInt::get(i64Type, 8), "shr8");
    llvm::Value *mid = builder.CreateTrunc(shr8, i24Type, "mid");
    llvm::Value *shr32 = builder.CreateLShr(
        x, llvm::ConstantInt::get(i64Type, 32), "shr32");
    llvm::Value *hi = builder.CreateTrunc(shr32, i32Type, "hi");
    llvm::Value *zlo = builder.CreateZExt(lo, i64Type, "zlo");
    llvm::Value *zmid = builder.CreateZExt(mid, i64Type, "zmid");
    llvm::Value *shmid = builder.CreateShl(
        zmid, llvm::ConstantInt::get(i64Type, 8), "shmid");
    llvm::Value *lowOr = builder.CreateOr(zlo, shmid, "low.or", true);
    llvm::Value *zhi = builder.CreateZExt(hi, i64Type, "zhi");
    llvm::Value *shhi = builder.CreateShl(
        zhi, llvm::ConstantInt::get(i64Type, 32), "shhi");
    llvm::Value *root = builder.CreateOr(lowOr, shhi, "full", true);
    builder.CreateRet(root);
  }

  // 2) 非连续位段（bits 8..15 缺失）。
  llvm::Function *gapFunction = makeFunction("bit_slice_gap", false);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(
        &gapFunction->getEntryBlock());
    llvm::Value *x = gapFunction->getArg(0);
    llvm::Value *lo = builder.CreateTrunc(x, i8Type, "lo");
    llvm::Value *shr16 = builder.CreateLShr(
        x, llvm::ConstantInt::get(i64Type, 16), "shr16");
    llvm::Value *mid = builder.CreateTrunc(shr16, i16Type, "mid");
    llvm::Value *zlo = builder.CreateZExt(lo, i64Type, "zlo");
    llvm::Value *zmid = builder.CreateZExt(mid, i64Type, "zmid");
    llvm::Value *shmid = builder.CreateShl(
        zmid, llvm::ConstantInt::get(i64Type, 16), "shmid");
    llvm::Value *root = builder.CreateOr(zlo, shmid, "full", true);
    builder.CreateRet(root);
  }

  // 3) 重叠位段：同一输出位来自源的不同位。
  llvm::Function *overlapFunction =
      makeFunction("bit_slice_overlap", false);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(
        &overlapFunction->getEntryBlock());
    llvm::Value *x = overlapFunction->getArg(0);
    llvm::Value *lo = builder.CreateTrunc(x, i16Type, "lo");
    llvm::Value *shr8 = builder.CreateLShr(
        x, llvm::ConstantInt::get(i64Type, 8), "shr8");
    llvm::Value *mid = builder.CreateTrunc(shr8, i24Type, "mid");
    llvm::Value *zlo = builder.CreateZExt(lo, i64Type, "zlo");
    llvm::Value *zmid = builder.CreateZExt(mid, i64Type, "zmid");
    llvm::Value *shmid = builder.CreateShl(
        zmid, llvm::ConstantInt::get(i64Type, 1), "shmid");
    llvm::Value *root = builder.CreateOr(zlo, shmid, "full", true);
    builder.CreateRet(root);
  }

  // 4) 源只有 8 位，但高位常量非零，不能当作 zext/sext。
  llvm::Function *upperFunction =
      makeFunction("bit_slice_nonzero_upper", false);
  {
    llvm::IRBuilder<llvm::NoFolder> builder(
        &upperFunction->getEntryBlock());
    llvm::Value *x = upperFunction->getArg(0);
    llvm::Value *lo = builder.CreateTrunc(x, i8Type, "lo");
    llvm::Value *zlo = builder.CreateZExt(lo, i64Type, "zlo");
    llvm::Value *one = llvm::ConstantInt::get(i64Type, 1);
    llvm::Value *upper = builder.CreateShl(
        one, llvm::ConstantInt::get(i64Type, 8), "upper");
    llvm::Value *root = builder.CreateOr(zlo, upper, "full", true);
    builder.CreateRet(root);
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  return expect(summary.BitSliceAssembliesFolded == 0,
                "unsound bit-slice assembly was folded") &&
         expect(summary.BitSliceSelectsCoalesced == 0,
                "negative module unexpectedly coalesced selects") &&
         expect(hasReturnedOr(mismatchFunction) &&
                    hasReturnedOr(gapFunction) &&
                    hasReturnedOr(overlapFunction) &&
                    hasReturnedOr(upperFunction),
                "negative bit-slice OR was modified") &&
         verifyOk(module,
                  "module failed verifier after negative bit-slice tests");
}

// C6 正例：O0/df::replace_problematic_chars 同形的 32/64 位 part_insert
// 高低位重组：同一条件的两个 select（i64 高分片 / i32 低分片），
// `and -4294967296` + `zext i32 -> i64` + `or disjoint` + `inttoptr`
// 必须提升为 `select i1 %c, ptr @calleeA, ptr @calleeB`。
bool testPartInsertPtrSelectReassembled() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-part-insert-select-ptr", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *calleeType = llvm::FunctionType::get(voidType, {i64Type}, false);
  llvm::Function *calleeA = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage,
      "part_insert_callee_a", module);
  llvm::Function *calleeB = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage,
      "part_insert_callee_b", module);
  for (llvm::Function *callee : {calleeA, calleeB}) {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage,
      "replace_problematic_chars", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<llvm::NoFolder> builder(entry);
  llvm::Value *loaded = builder.CreateLoad(
      i32Type,
      llvm::ConstantExpr::getIntToPtr(
          llvm::ConstantInt::get(i64Type, 132408), ptrType),
      "unique");
  llvm::Value *condition = builder.CreateICmpEQ(
      loaded, llvm::ConstantInt::get(i32Type, 0), "cond");
  llvm::Value *loSelect = builder.CreateSelect(
      condition,
      llvm::ConstantExpr::getPtrToInt(calleeA, i32Type),
      llvm::ConstantExpr::getPtrToInt(calleeB, i32Type), "lo.sel");
  llvm::Value *hiSelect = builder.CreateSelect(
      condition,
      llvm::ConstantExpr::getPtrToInt(calleeA, i64Type),
      llvm::ConstantExpr::getPtrToInt(calleeB, i64Type), "hi.sel");
  llvm::Value *hi = builder.CreateAnd(
      hiSelect, llvm::ConstantInt::getSigned(i64Type, -4294967296LL), "hi");
  llvm::Value *lo = builder.CreateZExt(loSelect, i64Type, "lo");
  llvm::Value *full = builder.CreateOr(hi, lo, "full", true);
  llvm::Value *target = builder.CreateIntToPtr(full, ptrType, "target");
  builder.CreateCall(calleeType, target, {function->getArg(0)});
  builder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  const llvm::SelectInst *calleeSelect = nullptr;
  unsigned intToPtrCount = 0;
  unsigned integerSelectCount = 0;
  unsigned integerGlueCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
      if (select->getType()->isPointerTy()) {
        calleeSelect = select;
      } else {
        ++integerSelectCount;
      }
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (binary->getOpcode() == llvm::Instruction::And ||
          binary->getOpcode() == llvm::Instruction::Or) {
        ++integerGlueCount;
      }
    }
    if (llvm::isa<llvm::IntToPtrInst>(inst) ||
        llvm::isa<llvm::ZExtInst>(inst) ||
        llvm::isa<llvm::SExtInst>(inst) ||
        llvm::isa<llvm::TruncInst>(inst)) {
      ++integerGlueCount;
    }
    if (llvm::isa<llvm::IntToPtrInst>(inst)) {
      ++intToPtrCount;
    }
  }
  return expect(summary.PointerChainsRecovered == 1,
                "part_insert pointer select was not counted as recovered") &&
         expect(intToPtrCount == 0,
                "part_insert select chain kept the inttoptr") &&
         expect(integerSelectCount == 0,
                "dead integer select survived part_insert recovery") &&
         expect(integerGlueCount == 0,
                "dead and/zext/or glue survived part_insert recovery") &&
         expect(calleeSelect != nullptr,
                "part_insert recovery did not create a ptr select") &&
         expect(calleeSelect != nullptr &&
                    calleeSelect->getCondition() == condition,
                "ptr select condition changed") &&
         expect(calleeSelect != nullptr &&
                    calleeSelect->getTrueValue() == calleeA &&
                    calleeSelect->getFalseValue() == calleeB,
                "ptr select branches do not match the original pointer pair") &&
         verifyOk(module,
                  "module failed verifier after part_insert select recovery");
}

// C6 正例：单指针高低位拆拼
// `or(and(ptrtoint(@A), -4294967296), zext(trunc(ptrtoint(@A))))` 必须折叠为
// `@A`，且中间整数链被清理干净。
bool testPartInsertSinglePointerReassembled() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-part-insert-single-ptr", context);
  module.setDataLayout("e-p:64:64:64");
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *global = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "part_insert_single_global");
  auto *functionType = llvm::FunctionType::get(ptrType, {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "part_insert_single", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<llvm::NoFolder> builder(entry);
  llvm::Value *ptrBits = llvm::ConstantExpr::getPtrToInt(global, i64Type);
  llvm::Value *lo32 = builder.CreateTrunc(ptrBits, i32Type, "lo32");
  llvm::Value *hi = builder.CreateAnd(
      ptrBits, llvm::ConstantInt::getSigned(i64Type, -4294967296LL), "hi");
  llvm::Value *lo = builder.CreateZExt(lo32, i64Type, "lo");
  llvm::Value *full = builder.CreateOr(hi, lo, "full", true);
  llvm::Value *target = builder.CreateIntToPtr(full, ptrType, "target");
  builder.CreateRet(target);

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned instructionCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    (void)inst;
    ++instructionCount;
  }
  llvm::Value *returned =
      function->getEntryBlock().getTerminator()->getOperand(0);
  return expect(summary.PointerChainsRecovered == 1,
                "single pointer part_insert was not counted as recovered") &&
         expect(returned == global,
                "single pointer part_insert did not fold to @global") &&
         expect(instructionCount == 1,
                "dead single pointer part_insert chain survived") &&
         verifyOk(module,
                  "module failed verifier after single pointer part_insert");
}

// C6 负例：不同条件、交叉指针分支、非精确掩码、低位 sext、分支含普通整数
// 常量都必须拒绝折叠。
bool testPartInsertPtrReassemblySkipsUnsoundCases() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-part-insert-negative", context);
  module.setDataLayout("e-p:64:64:64");
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *calleeType = llvm::FunctionType::get(voidType, {i64Type}, false);
  llvm::Function *calleeA = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage,
      "part_insert_neg_callee_a", module);
  llvm::Function *calleeB = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage,
      "part_insert_neg_callee_b", module);
  for (llvm::Function *callee : {calleeA, calleeB}) {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateRetVoid();
  }
  auto *functionType = llvm::FunctionType::get(
      voidType, {i1Type, i1Type, i64Type}, false);
  auto createFunction = [&](const char *name) {
    llvm::Function *function = llvm::Function::Create(
        functionType, llvm::GlobalValue::ExternalLinkage, name, module);
    llvm::BasicBlock::Create(context, "entry", function);
    return function;
  };
  auto emitAssembly = [&](llvm::IRBuilder<llvm::NoFolder> &builder,
                          llvm::Value *hiSource, llvm::Value *loSource,
                          llvm::ConstantInt *mask, unsigned extensionOpcode) {
    llvm::Value *hi = builder.CreateAnd(hiSource, mask, "hi");
    llvm::Value *wide =
        extensionOpcode == llvm::Instruction::ZExt
            ? builder.CreateZExt(loSource, i64Type, "lo.wide")
            : builder.CreateSExt(loSource, i64Type, "lo.wide");
    return builder.CreateOr(hi, wide, "full", true);
  };
  auto finishFunction = [&](llvm::IRBuilder<llvm::NoFolder> &builder,
                            llvm::Function *function, llvm::Value *full) {
    llvm::Value *target = builder.CreateIntToPtr(full, ptrType, "target");
    builder.CreateCall(calleeType, target, {function->getArg(2)});
    builder.CreateRetVoid();
  };
  llvm::ConstantInt *exactMask =
      llvm::ConstantInt::getSigned(i64Type, -4294967296LL);

  {
    llvm::Function *function = createFunction("part_insert_diff_cond");
    llvm::IRBuilder<llvm::NoFolder> builder(&function->getEntryBlock());
    llvm::Value *hiSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i64Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i64Type), "hi.sel");
    llvm::Value *loSelect = builder.CreateSelect(
        function->getArg(1),
        llvm::ConstantExpr::getPtrToInt(calleeA, i32Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i32Type), "lo.sel");
    finishFunction(builder, function,
                   emitAssembly(builder, hiSelect, loSelect, exactMask,
                                llvm::Instruction::ZExt));
  }
  {
    llvm::Function *function = createFunction("part_insert_crossed_branches");
    llvm::IRBuilder<llvm::NoFolder> builder(&function->getEntryBlock());
    llvm::Value *hiSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i64Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i64Type), "hi.sel");
    llvm::Value *loSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeB, i32Type),
        llvm::ConstantExpr::getPtrToInt(calleeA, i32Type), "lo.sel");
    finishFunction(builder, function,
                   emitAssembly(builder, hiSelect, loSelect, exactMask,
                                llvm::Instruction::ZExt));
  }
  {
    llvm::Function *function = createFunction("part_insert_bad_mask");
    llvm::IRBuilder<llvm::NoFolder> builder(&function->getEntryBlock());
    llvm::Value *hiSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i64Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i64Type), "hi.sel");
    llvm::Value *loSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i32Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i32Type), "lo.sel");
    finishFunction(
        builder, function,
        emitAssembly(builder, hiSelect, loSelect,
                     llvm::ConstantInt::getSigned(i64Type, -512LL),
                     llvm::Instruction::ZExt));
  }
  {
    llvm::Function *function = createFunction("part_insert_low_sext");
    llvm::IRBuilder<llvm::NoFolder> builder(&function->getEntryBlock());
    llvm::Value *hiSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i64Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i64Type), "hi.sel");
    llvm::Value *loSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i32Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i32Type), "lo.sel");
    finishFunction(builder, function,
                   emitAssembly(builder, hiSelect, loSelect, exactMask,
                                llvm::Instruction::SExt));
  }
  {
    llvm::Function *function =
        createFunction("part_insert_high_integer_branch");
    llvm::IRBuilder<llvm::NoFolder> builder(&function->getEntryBlock());
    llvm::Value *hiSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i64Type),
        llvm::ConstantInt::get(i64Type, 12345), "hi.sel");
    llvm::Value *loSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i32Type),
        llvm::ConstantInt::get(i32Type, 12345), "lo.sel");
    finishFunction(builder, function,
                   emitAssembly(builder, hiSelect, loSelect, exactMask,
                                llvm::Instruction::ZExt));
  }
  {
    llvm::Function *function =
        createFunction("part_insert_low_integer_branch");
    llvm::IRBuilder<llvm::NoFolder> builder(&function->getEntryBlock());
    llvm::Value *hiSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i64Type),
        llvm::ConstantExpr::getPtrToInt(calleeB, i64Type), "hi.sel");
    llvm::Value *loSelect = builder.CreateSelect(
        function->getArg(0),
        llvm::ConstantExpr::getPtrToInt(calleeA, i32Type),
        llvm::ConstantInt::get(i32Type, 4660), "lo.sel");
    finishFunction(builder, function,
                   emitAssembly(builder, hiSelect, loSelect, exactMask,
                                llvm::Instruction::ZExt));
  }

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);

  unsigned negativeFunctionCount = 0;
  bool allUnfolded = true;
  for (llvm::Function &function : module) {
    if (function.isDeclaration() ||
        function.getName().starts_with("part_insert_neg_callee")) {
      continue;
    }
    ++negativeFunctionCount;
    unsigned intToPtrCount = 0;
    unsigned ptrSelectCount = 0;
    unsigned intSelectCount = 0;
    unsigned orCount = 0;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (llvm::isa<llvm::IntToPtrInst>(inst)) {
        ++intToPtrCount;
      }
      if (auto *select = llvm::dyn_cast<llvm::SelectInst>(&inst)) {
        if (select->getType()->isPointerTy()) {
          ++ptrSelectCount;
        } else {
          ++intSelectCount;
        }
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
        if (binary->getOpcode() == llvm::Instruction::Or) {
          ++orCount;
        }
      }
    }
    allUnfolded &= intToPtrCount == 1 && ptrSelectCount == 0 &&
                   intSelectCount == 2 && orCount == 1;
  }
  return expect(summary.PointerChainsRecovered == 0,
                "unsound part_insert pointer reassembly was folded") &&
         expect(negativeFunctionCount == 6,
                "negative part_insert function count mismatch") &&
         expect(allUnfolded,
                "unsound part_insert integer assembly was modified") &&
         verifyOk(module,
                  "module failed verifier after negative part_insert tests");
}

// 正例：已标注（i32@32）与 InstCombine 拆分后无标注（i8@0 + i24@8，含嵌套 trunc）
// 混合切片 PHI 一次性合组为单个 i64 PHI，并删除全部拆分 lshr/trunc。
bool testPhiCoalescingMixedAnnotatedAndUnannotatedNestedTrunc() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-mixed-annotated-unannotated", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_ann_sink");
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i64Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_mixed_annotated_unannotated", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(function->getArg(0), left, right);

  auto emitSlices = [&](llvm::BasicBlock *block, llvm::Value *src) {
    llvm::IRBuilder<> b(block);
    llvm::Value *low32 = b.CreateTrunc(src, i32Type);
    llvm::Value *s0 = b.CreateTrunc(src, i8Type);
    llvm::Value *midShr = b.CreateLShr(low32, llvm::ConstantInt::get(i32Type, 8));
    llvm::Value *s8 = b.CreateTrunc(midShr, i24Type);
    llvm::Value *hiShr = b.CreateLShr(src, llvm::ConstantInt::get(i64Type, 32));
    llvm::Value *s32 = b.CreateTrunc(hiShr, i32Type);
    b.CreateBr(merge);
    return std::tuple<llvm::Value *, llvm::Value *, llvm::Value *>{s0, s8, s32};
  };
  auto [l0, l8, l32] = emitSlices(left, function->getArg(1));
  auto [r0, r8, r32] = emitSlices(right, function->getArg(2));

  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *p0 = mergeBuilder.CreatePHI(i8Type, 2, "R12.off0");
  llvm::PHINode *p8 = mergeBuilder.CreatePHI(i24Type, 2, "R12.off8");
  llvm::PHINode *p32 = mergeBuilder.CreatePHI(i32Type, 2, "R12.range_summary_ssa");
  p0->addIncoming(l0, left);
  p0->addIncoming(r0, right);
  p8->addIncoming(l8, left);
  p8->addIncoming(r8, right);
  p32->addIncoming(l32, left);
  p32->addIncoming(r32, right);
  p32->setMetadata("notdec.register.summary_ssa.phi",
                   summaryPhiMetadataWithOffset(context, "R12", 32));
  llvm::Value *z0 = mergeBuilder.CreateZExt(p0, i64Type);
  llvm::Value *z8 = mergeBuilder.CreateZExt(p8, i64Type);
  llvm::Value *sh8 = mergeBuilder.CreateShl(z8, llvm::ConstantInt::get(i64Type, 8));
  llvm::Value *or0 = mergeBuilder.CreateOr(sh8, z0);
  llvm::Value *z32 = mergeBuilder.CreateZExt(p32, i64Type);
  llvm::Value *sh32 = mergeBuilder.CreateShl(z32, llvm::ConstantInt::get(i64Type, 32));
  llvm::Value *root = mergeBuilder.CreateOr(or0, sh32);
  mergeBuilder.CreateStore(root, sink);
  mergeBuilder.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);
  unsigned phiCount = 0;
  unsigned lshrCount = 0;
  llvm::PHINode *widePhi = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      ++phiCount;
      if (phi->getType() == i64Type) {
        widePhi = phi;
      }
    }
    if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (bin->getOpcode() == llvm::Instruction::LShr) {
        ++lshrCount;
      }
    }
  }
  return expect(summary.PhiGroupsCoalesced == 1,
                "mixed annotated+unannotated group was not coalesced") &&
         expect(phiCount == 1 && widePhi != nullptr &&
                    widePhi->getIncomingValueForBlock(left) == function->getArg(1) &&
                    widePhi->getIncomingValueForBlock(right) == function->getArg(2),
                "mixed annotated+unannotated group did not produce clean i64 PHI") &&
         expect(lshrCount == 0,
                "mixed annotated+unannotated group left dead lshr instructions") &&
         verifyOk(module, "module failed verifier after mixed annotated test");
}

// 正例：EarlyCSE 跨寄存器合并后的兄弟切片 PHI（RSI@0 + RAX@32）合组为单个 i64 PHI。
bool testPhiCoalescingCrossRegisterSiblings() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-cross-register", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "cross_reg_sink");
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i64Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_cross_register", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(function->getArg(0), left, right);

  llvm::IRBuilder<> lb(left);
  llvm::Value *l0 = lb.CreateTrunc(function->getArg(1), i32Type);
  llvm::Value *l32 = lb.CreateTrunc(
      lb.CreateLShr(function->getArg(1), llvm::ConstantInt::get(i64Type, 32)),
      i32Type);
  lb.CreateBr(merge);

  llvm::IRBuilder<> rb(right);
  llvm::Value *r0 = rb.CreateTrunc(function->getArg(2), i32Type);
  llvm::Value *r32 = rb.CreateTrunc(
      rb.CreateLShr(function->getArg(2), llvm::ConstantInt::get(i64Type, 32)),
      i32Type);
  rb.CreateBr(merge);

  llvm::IRBuilder<> mb(merge);
  llvm::PHINode *p0 = mb.CreatePHI(i32Type, 2, "RSI.range_summary_ssa");
  llvm::PHINode *p32 = mb.CreatePHI(i32Type, 2, "RAX.range_summary_ssa");
  p0->addIncoming(l0, left);
  p0->addIncoming(r0, right);
  p0->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RSI", 0));
  p32->addIncoming(l32, left);
  p32->addIncoming(r32, right);
  p32->setMetadata("notdec.register.summary_ssa.phi",
                   summaryPhiMetadataWithOffset(context, "RAX", 32));
  llvm::Value *z0 = mb.CreateZExt(p0, i64Type);
  llvm::Value *z32 = mb.CreateZExt(p32, i64Type);
  llvm::Value *sh32 = mb.CreateShl(z32, llvm::ConstantInt::get(i64Type, 32));
  llvm::Value *root = mb.CreateOr(sh32, z0);
  mb.CreateStore(root, sink);
  mb.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);
  unsigned phiCount = 0;
  unsigned lshrCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (llvm::isa<llvm::PHINode>(inst)) {
      ++phiCount;
    }
    if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (bin->getOpcode() == llvm::Instruction::LShr) {
        ++lshrCount;
      }
    }
  }
  return expect(summary.PhiGroupsCoalesced == 1 && phiCount == 1 &&
                    lshrCount == 0,
                "cross-register sibling PHIs were not coalesced cleanly") &&
         verifyOk(module, "module failed verifier after cross-register test");
}

// 正例：32 位切片组（i8@0 + i24@8）由 64 位源提供低 32 位，并在消费端零扩展
// 拼成 i64：合并为单个 i32 PHI（trunc i64 入边，无 lshr）+ zext i32 to i64。
bool testPhiCoalescingWiderSourceAndWiderConcatRoot() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-phi-wider-source-concat", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "wider_concat_sink");
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i64Type, i8Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_coalesce_wider_source_concat", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> eb(entry);
  eb.CreateCondBr(function->getArg(0), left, right);

  llvm::IRBuilder<> lb(left);
  llvm::Value *l0 = lb.CreateTrunc(function->getArg(1), i8Type);
  llvm::Value *l8 = lb.CreateTrunc(
      lb.CreateLShr(function->getArg(1), llvm::ConstantInt::get(i64Type, 8)),
      i24Type);
  lb.CreateBr(merge);

  llvm::IRBuilder<> rb(right);
  rb.CreateBr(merge);

  llvm::IRBuilder<> mb(merge);
  llvm::PHINode *p0 = mb.CreatePHI(i8Type, 2, "RSI.range_summary_ssa");
  llvm::PHINode *p8 = mb.CreatePHI(i24Type, 2, "RSI.range_summary_ssa.1");
  p0->addIncoming(l0, left);
  p0->addIncoming(function->getArg(2), right);
  p0->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RSI", 0));
  p8->addIncoming(l8, left);
  p8->addIncoming(llvm::ConstantInt::get(i24Type, 0), right);
  p8->setMetadata("notdec.register.summary_ssa.phi",
                  summaryPhiMetadataWithOffset(context, "RSI", 8));
  llvm::Value *z0 = mb.CreateZExt(p0, i64Type);
  llvm::Value *z8 = mb.CreateZExt(p8, i64Type);
  llvm::Value *sh8 = mb.CreateShl(z8, llvm::ConstantInt::get(i64Type, 8));
  llvm::Value *root = mb.CreateOr(sh8, z0);
  mb.CreateStore(root, sink);
  mb.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);
  unsigned phiCount = 0;
  unsigned lshrCount = 0;
  llvm::PHINode *widePhi = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      ++phiCount;
      if (phi->getType() == i32Type) {
        widePhi = phi;
      }
    }
    if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (bin->getOpcode() == llvm::Instruction::LShr) {
        ++lshrCount;
      }
    }
  }
  return expect(summary.PhiGroupsCoalesced == 1 && phiCount == 1 &&
                    widePhi != nullptr && lshrCount == 0,
                "32-bit slice group with 64-bit source/concat did not coalesce cleanly") &&
         verifyOk(module, "module failed verifier after wider concat test");
}

// 正例：入边 bit-slice assembly 先由 foldBitSliceAssemblies 折叠成 trunc i64，
// 随后无标注切片 PHI（df::main bb_12454 形态）被合并为单个 i64 PHI。
bool testFoldBitSliceAssemblyBeforePhiCoalescing() {
  llvm::LLVMContext context;
  llvm::Module module("post-rewrite-fold-before-phi", context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fold_before_phi_sink");
  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "fold_assembly_before_phi_coalesce", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> eb(entry);
  eb.CreateCondBr(function->getArg(0), left, right);

  llvm::IRBuilder<> lb(left);
  llvm::Value *x = function->getArg(1);
  llvm::Value *b0 = lb.CreateTrunc(x, i8Type);
  llvm::Value *b8 = lb.CreateTrunc(
      lb.CreateLShr(x, llvm::ConstantInt::get(i64Type, 8)), i24Type);
  llvm::Value *assembledLow32 = lb.CreateOr(
      lb.CreateShl(lb.CreateZExt(b8, i32Type), llvm::ConstantInt::get(i32Type, 8)),
      lb.CreateZExt(b0, i32Type));
  llvm::Value *hi32 = lb.CreateTrunc(
      lb.CreateLShr(x, llvm::ConstantInt::get(i64Type, 32)), i32Type);
  lb.CreateBr(merge);

  llvm::IRBuilder<> rb(right);
  rb.CreateBr(merge);

  llvm::IRBuilder<> mb(merge);
  llvm::PHINode *p0 = mb.CreatePHI(i32Type, 2, "storemerge.off0");
  llvm::PHINode *p32 = mb.CreatePHI(i32Type, 2, "storemerge.off32");
  p0->addIncoming(assembledLow32, left);
  p0->addIncoming(llvm::ConstantInt::get(i32Type, 0), right);
  p32->addIncoming(hi32, left);
  p32->addIncoming(llvm::ConstantInt::get(i32Type, 0), right);
  llvm::Value *root = mb.CreateOr(
      mb.CreateShl(mb.CreateZExt(p32, i64Type), llvm::ConstantInt::get(i64Type, 32)),
      mb.CreateZExt(p0, i64Type));
  mb.CreateStore(root, sink);
  mb.CreateRetVoid();

  auto summary = notdec::bin2llvm::runNativeRegisterPostRewritePeephole(module);
  unsigned phiCount = 0;
  unsigned lshrCount = 0;
  llvm::PHINode *widePhi = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      ++phiCount;
      if (phi->getType() == i64Type) {
        widePhi = phi;
      }
    }
    if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (bin->getOpcode() == llvm::Instruction::LShr) {
        ++lshrCount;
      }
    }
  }
  return expect(summary.BitSliceAssembliesFolded >= 1 &&
                    summary.PhiGroupsCoalesced == 1 && phiCount == 1 &&
                    widePhi != nullptr &&
                    widePhi->getIncomingValueForBlock(left) == x &&
                    lshrCount == 0,
                "foldBitSliceAssemblies before PHI coalescing did not collapse to single i64 PHI") &&
         verifyOk(module, "module failed verifier after fold-before-phi test");
}

int main() {
  bool ok = true;
  ok &= testDeadFlagStoreBeforeCallIsRemoved();
  ok &= testPostRewriteInstCombineExposesDeadFlagStore();
  ok &= testPartialEntryMaskDoesNotCreateNarrowParam();
  ok &= testInternalSignatureRewriteUsesNarrowEntryRangeArg();
  ok &= testNarrowEntryRangeDoesNotCreateWholeEntryLoad();
  ok &= testBranchPartialReadUsesNarrowRangePhi();
  ok &= testBranchFullLoadAfterPartialWriteUsesNarrowRangePhi();
  ok &= testLoopPartialWriteUsesNarrowRangePhi();
  ok &= testLowBitPeepholeRewritesFullLoadTrunc();
  ok &= testLowBitPeepholeRewritesShiftTrunc();
  ok &= testLowBitPeepholeSkipsMultiUseFullLoad();
  ok &= testByteIndexPeepholeNarrowsByteOnlyWideRead();
  ok &= testByteIndexPeepholeSkipsWideReadInRegion();
  ok &= testByteIndexPeepholeSkipsRealCallInRegion();
  ok &= testByteIndexPeepholeSkipsWithoutByteRead();
  ok &= testByteIndexPeepholeSkipsMultiUseWideRead();
  ok &= testWidthNarrowNarrowsRegisterMove();
  ok &= testWidthNarrowNarrowsToHalfWordObservation();
  ok &= testWidthNarrowHandlesConstantShift();
  ok &= testZeroExtensionMaterializationCollapsed();
  ok &= testZeroExtensionMaterializationRequiresAdjacency();
  ok &= testWidthNarrowSkipsDivision();
  ok &= testDeadFlagStorePeepholeRemovesDeadChain();
  ok &= testDeadFlagStorePeepholeKeepsReadFlag();
  ok &= testPostRewritePeepholeSimplifiesExtractFromInsertedRange();
  ok &= testConstantDivisionMagicFold();
  ok &= testConstantDivisionUnknownMagicIsLeftAlone();
  ok &= testConstantDivisionMagicFoldI386();
  ok &= testSignedConstantDivisionMagicFoldI386();
  ok &= testSignedConstantDivisionMagicFoldX86_64();
  ok &= testNarrowProductMagicFold16Bit();
  ok &= testNarrowSourceWideningFold();
  ok &= testRepzPrecheckBranchFolds();
  ok &= testStoreLoadForwardStopsAtCall();
  ok &= testStoreLoadForwardSkipsNonConstantValue();
  ok &= testStoreLoadForwardInvalidatedByPartialWrite();
  ok &= testSetccAndSplitsWideBitwiseByLowPrefixWrite();
  ok &= testConstantPartialReadForwardFoldsAndZero();
  ok &= testNarrowWriteWideCopySplitsIntoHalves();
  ok &= testPtrToIntChainRecoveredToGep();
  ok &= testPtrToIntSelectWithNullRecovered();
  ok &= testPtrToIntLoopPhiRecovered();
  ok &= testPtrToIntPtrToIntSumNotRecovered();
  ok &= testIntToPtrFromIntegerOrZeroPhiNotRecovered();
  ok &= testFunctionPointerLoadLiftAndStoreGuard();
  ok &= testFunctionPointerLoadLiftSharedIntToPtr();
  ok &= testFunctionPointerLoadLiftEscapedAllocaGuard();
  ok &= testFunctionPointerLoadLiftWriteCallBeforeLoadGuard();
  ok &= testPhiCoalescingDiamondFourSlices();
  ok &= testPhiCoalescingLoopSccI8I56();
  ok &= testPhiCoalescingMixedEdge();
  ok &= testPhiCoalescingSkipsIndependentNarrowSlices();
  ok &= testPhiCoalescingSkipsOver64BitSlices();
  ok &= testSignedComparisonFlagsFoldsConstantEchoShape();
  ok &= testSignedComparisonFlagsFoldsOrZeroTestEchoBb2517();
  ok &= testSignedComparisonFlagsFoldsNonConstantSub();
  ok &= testSignedComparisonFlagsFoldsNegativeI8Constant();
  ok &= testSignedComparisonFlagsSkipsWrongOffsetConstant();
  ok &= testSplitPtrToIntFoldsLow8High56();
  ok &= testSplitPtrToIntFoldsHalvesAndThreeSlices();
  ok &= testSplitPtrToIntSkipsMixedGlobalsAndIncompleteMask();
  ok &= testBitSliceAssembliesFoldCommonExtractSource();
  ok &= testBitSliceAssembliesFoldShiftedSignExtension();
  ok &= testBitSliceSelectsCoalesceAndFold();
  ok &= testBitSliceSelectsSharedDeadOperandDoesNotCrash();
  ok &= testUnannotatedSlicePhisCoalesceAndFold();
  ok &= testBitSliceFoldSkipsUnsoundCases();
  ok &= testPartInsertPtrSelectReassembled();
  ok &= testPartInsertSinglePointerReassembled();
  ok &= testPartInsertPtrReassemblySkipsUnsoundCases();
  ok &= testPhiCoalescingMixedAnnotatedAndUnannotatedNestedTrunc();
  ok &= testPhiCoalescingCrossRegisterSiblings();
  ok &= testPhiCoalescingWiderSourceAndWiderConcatRoot();
  ok &= testFoldBitSliceAssemblyBeforePhiCoalescing();
  return ok ? 0 : 1;
}
