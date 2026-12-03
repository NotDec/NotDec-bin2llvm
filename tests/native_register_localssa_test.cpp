#include "RegisterTestHarness.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"

#include <map>
#include <string>

namespace {

uint64_t countRegisterLoads(llvm::Function &function, llvm::StringRef name) {
  std::string wanted = ("name=" + name).str();
  uint64_t count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    llvm::MDNode *metadata = load->getMetadata("notdec.register.access");
    if (metadata == nullptr) {
      continue;
    }
    for (const llvm::MDOperand &operand : metadata->operands()) {
      auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
      if (text != nullptr && text->getString() == wanted) {
        ++count;
      }
    }
  }
  return count;
}

uint64_t countRegisterStores(llvm::Function &function, llvm::StringRef name) {
  std::string wanted = ("name=" + name).str();
  uint64_t count = 0;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    llvm::MDNode *metadata = store->getMetadata("notdec.register.access");
    if (metadata == nullptr) {
      continue;
    }
    for (const llvm::MDOperand &operand : metadata->operands()) {
      auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
      if (text != nullptr && text->getString() == wanted) {
        ++count;
      }
    }
  }
  return count;
}

const llvm::CallInst *firstBoundary(llvm::Function &function,
                                    notdec::bin2llvm::NativeRegisterBoundaryKind kind) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info && info->Kind == kind) {
      return call;
    }
  }
  return nullptr;
}

bool sliceHasZextLow32(llvm::Value *root) {
  llvm::SmallVector<llvm::Value *, 16> worklist{root};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  unsigned budget = 48;
  while (!worklist.empty() && budget-- != 0) {
    llvm::Value *value = worklist.pop_back_val();
    if (value == nullptr || !seen.insert(value).second) {
      continue;
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
      if (zext->getType()->isIntegerTy(64) &&
          zext->getSrcTy()->isIntegerTy(32)) {
        return true;
      }
    }
    // InstCombine 会把 zext(trunc x) 折成 `and x, 0xFFFFFFFF`：高 32 位清零
    // 与 zext 等价。
    if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      if (bin->getOpcode() == llvm::Instruction::And &&
          bin->getType()->isIntegerTy(64)) {
        for (llvm::Value *operand : bin->operands()) {
          if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand)) {
            uint64_t mask = constant->getZExtValue();
            if ((mask & 0xFFFFFFFF00000000ull) == 0 &&
                (mask & 0xFFFFFFFFull) == 0xFFFFFFFFull) {
              return true;
            }
          }
        }
      }
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr || llvm::isa<llvm::CallBase>(inst)) {
      continue;
    }
    for (llvm::Value *operand : inst->operand_values()) {
      worklist.push_back(operand);
    }
  }
  return false;
}

// 函数内寄存器写 → SSA；调用后读 → notdec.reg.call_out；出口保留最后一次写。
bool testLocalBoundaryCallOut() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-call-out", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "external_writer", module);
  llvm::Function *function = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "local_ssa_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *first = loadRegister(builder, rdi, "RDI", "first");
  llvm::Value *sum = builder.CreateAdd(
      first, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 1), "sum");
  storeRegister(builder, rax, sum, "RAX");
  builder.CreateCall(calleeType, external);
  llvm::Value *second = loadRegister(builder, rdi, "RDI", "second");
  storeRegister(builder, rax, second, "RAX");
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSASummary summary =
      notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewritten = module.getFunction("local_ssa_user");
  bool ok = true;
  ok &= expect(rewritten != nullptr, "local SSA user function missing");
  ok &= expect(summary.FunctionsSeen == 1, "local SSA did not see the function");
  ok &= expect(countRegisterLoads(*rewritten, "RDI") == 0,
               "entry/post-call RDI reads were not replaced by boundaries");
  ok &= expect(countRegisterStores(*rewritten, "RAX") == 0,
               "local register stores were not all consumed by exit anchors");
  ok &= expect(summary.ExitAnchors >= 1,
               "local SSA did not create an exit anchor");
  ok &= expect(summary.CallOutNodes >= 1,
               "local SSA did not create a call_out boundary");

  const llvm::CallInst *callOut =
      firstBoundary(*rewritten, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut);
  ok &= expect(callOut != nullptr, "call_out boundary missing");
  if (callOut != nullptr) {
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*callOut);
    ok &= expect(info.has_value() && info->Global == rdi,
                 "call_out boundary is not for RDI");
    auto *preCall = info ? llvm::dyn_cast_or_null<llvm::CallBase>(info->Value)
                         : nullptr;
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> preInfo =
        preCall != nullptr ? notdec::bin2llvm::parseNativeRegisterBoundary(*preCall)
                           : std::nullopt;
    ok &= expect(preInfo &&
                     preInfo->Kind ==
                         notdec::bin2llvm::NativeRegisterBoundaryKind::Entry &&
                     preInfo->Global == rdi,
                 "call_out pre value is not the RDI entry boundary");
    // 边界节点必须紧跟在真实调用后面。
    auto *producer = llvm::dyn_cast_or_null<llvm::CallBase>(callOut->getPrevNode());
    ok &= expect(producer != nullptr && producer->getCalledFunction() == external,
                 "call_out boundary is not right after the real call");
  }
  return ok && verifyOk(module, "module failed verifier after local SSA call-out");
}

// 局部区间拼装用标准位运算：x86-64 低 32 位写（低 32 位 + 高 32 位清零）
// 读回整寄存器时必须是 zext，而不是不透明的 notdec.reg.insert。
bool testLocalStandardBitOps() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-standard-bit-ops", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rdi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), llvm::Type::getInt32Ty(context), 64, 32);

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "low32_lift", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *low = builder.CreateCall(partialRead32, {rdi, builder.getInt64(0)},
                                        "low");
  builder.CreateCall(partialWrite32, {rax, low, builder.getInt64(0)});
  builder.CreateCall(
      partialWrite32,
      {rax, llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0),
       builder.getInt64(32)});
  llvm::Value *full = loadRegister(builder, rax, "RAX", "full");
  builder.CreateStore(full, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten = module.getFunction("low32_lift");
  bool ok = true;
  ok &= expect(rewritten != nullptr, "low32 lift function missing");
  ok &= expect(countRegisterLoads(*rewritten, "RAX") == 0,
               "internal RAX read was not SSA-ized");
  ok &= expect(!moduleHasUsedFunctionNamed(
                   module, "notdec.reg.insert.i64.i32"),
               "local SSA fell back to the opaque reg.insert helper");
  ok &= expect(!moduleHasUsedFunctionNamed(
                   module, "notdec.reg.extract.i64.i32"),
               "local SSA fell back to the opaque reg.extract helper");

  // 存到 sink 的值必须由低 32 位的零扩展构成。
  bool zeroExtended = false;
  llvm::StoreInst *stored = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand()->stripPointerCasts() == sink) {
        stored = store;
      }
    }
  }
  ok &= expect(stored != nullptr, "sink store missing after local SSA");
  if (stored != nullptr) {
    zeroExtended = sliceHasZextLow32(stored->getValueOperand());
  }
  ok &= expect(zeroExtended,
               "low32 write did not become a zero-extended full value");
  return ok && verifyOk(module, "module failed verifier after standard bit ops");
}


// 局部写只应清掉它真正覆盖的 range 的待物化调用链：同寄存器其它 range 的
// 调用后状态必须保留（否则 call_out 被静默丢弃，读会退回调用前的值）。
bool testLocalWriteKeepsOtherRangeCallChain() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-chain-per-range", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt32Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "hi_sink");

  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rdi->getType(), llvm::Type::getInt32Ty(context), 64, 32);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdi->getType(), llvm::Type::getInt32Ty(context), 64, 32);

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "external_clobber", module);
  llvm::Function *function = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "chain_per_range", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *lowBits =
      builder.CreateCall(partialRead32, {rdi, builder.getInt64(0)}, "low");
  builder.CreateCall(calleeType, external);
  // 调用之后先写高 32 位，再读低 32 位：低 32 位必须来自 call_out 链。
  // 不能写 offset 0 的 32 位段：x86-64 的 E* 写会清零高 32 位，是整寄存器
  // 写语义，与本测试要验证的"只清覆盖 range"不是一回事。
  builder.CreateCall(partialWrite32, {rdi, lowBits, builder.getInt64(32)});
  llvm::Value *postLow =
      builder.CreateCall(partialRead32, {rdi, builder.getInt64(0)}, "post_low");
  builder.CreateStore(postLow, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSASummary summary =
      notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewritten = module.getFunction("chain_per_range");

  bool sawLowCallOut = false;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info && info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut &&
        info->Global == rdi && info->BitOffset == 0) {
      sawLowCallOut = true;
    }
  }
  return expect(rewritten != nullptr, "chain-per-range function missing") &&
         expect(summary.CallOutNodes >= 1,
                "no call_out boundary was materialized") &&
         expect(sawLowCallOut,
                "low range lost its post-call value after a high-range write") &&
         verifyOk(module, "module failed verifier after per-range chain test");
}


// 外部/未知调用点要生成 notdec.reg.call_in 证据锚点：值是调用前那一刻的
// SSA 值，位置紧贴调用之前。
bool testLocalCallInEvidence() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-call-in", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      calleeType, llvm::GlobalValue::ExternalLinkage, "external_evidence",
      module);
  llvm::Function *function = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "evidence_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *loaded = loadRegister(builder, rdi, "RDI", "loaded");
  llvm::Value *computed = builder.CreateAdd(
      loaded, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 3),
      "computed");
  storeRegister(builder, rdi, computed, "RDI");
  builder.CreateCall(calleeType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSASummary summary =
      notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewritten = module.getFunction("evidence_user");

  const llvm::CallInst *callIn = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info && info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
        info->Global == rdi) {
      callIn = call;
    }
  }

  bool ok = true;
  ok &= expect(rewritten != nullptr, "evidence user function missing");
  ok &= expect(summary.CallInNodes >= 1,
               "local SSA did not emit any call_in evidence anchor");
  ok &= expect(callIn != nullptr, "RDI call_in evidence anchor missing");
  if (callIn != nullptr) {
    auto *nextCall = llvm::dyn_cast_or_null<llvm::CallBase>(callIn->getNextNode());
    ok &= expect(nextCall != nullptr && nextCall->getCalledFunction() == external,
                 "call_in anchor is not right before the real call");
    ok &= expect(callIn->getPrevNode() != nullptr &&
                     callIn->getPrevNode()->getType() ==
                         llvm::Type::getInt64Ty(context),
                 "call_in anchor lost its pre-call value operand");
    // 值必须是"写回 RDI 的那个计算"，而不是入口读或其它寄存器。
    auto *pre = llvm::dyn_cast_or_null<llvm::Instruction>(callIn->getArgOperand(2));
    ok &= expect(pre != nullptr && pre->getFunction() == rewritten,
                 "call_in pre value is not an instruction of the same function");
  }
  return ok && verifyOk(module, "module failed verifier after call_in evidence");
}

// IgnoredRegisters（ESP/RSP）在 LocalBoundary 下不能生成
// notdec.reg.entry(@ESP)：入口读必须保留普通 load @ESP，否则后续栈参数
// 识别和 NativeStackFrameCleanup 都失去可分析的 SP 坐标。
bool testIgnoredStackPointerKeepsPlainLoad() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-ignored-stack-pointer", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *esp =
      createRegisterGlobal(module, "ESP", i32, 0, 4);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "ignored_sp_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *espValue = builder.CreateLoad(i32, esp, "ESP.entry");
  llvm::Value *argAddress = builder.CreateAdd(
      espValue, llvm::ConstantInt::get(i32, 4), "stack.arg.address");
  llvm::Value *argPointer =
      builder.CreateIntToPtr(argAddress, builder.getPtrTy());
  llvm::Value *stackArg =
      builder.CreateLoad(i32, argPointer, "stack.arg.load");
  builder.CreateStore(stackArg, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("ignored_sp_user");
  bool ok = expect(function != nullptr, "ignored SP function is missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(countRegisterLoads(*function, "ESP") >= 1,
               "ESP entry read was not kept as a plain register load");
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    ok &= expect(!(info &&
                   info->Kind ==
                       notdec::bin2llvm::NativeRegisterBoundaryKind::Entry &&
                   info->Global == esp),
                 "ESP still has a notdec.reg.entry boundary");
  }
  return ok && verifyOk(module,
                        "module failed verifier after ignored SP entry test");
}

// InstCombine 会把寄存器指针 PHI 折成 `load(select i1, ptr @R1, ptr @R2)`。
// 规整阶段必须把 select 两侧都展开成直接寄存器 load 再交给局部 SSA，
// 否则裸 load 会绕过 SSA 值图，读到未初始化的寄存器全局。
bool testCanonicalizeRegisterPointerSelectLoad() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-select-pointer-load", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "select_pointer_sink");

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "select_pointer_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rbx,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x11),
                "RBX");
  storeRegister(builder, rax,
                llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0x22),
                "RAX");
  llvm::Value *flag = loadRegister(builder, rdi, "RDI", "flag");
  llvm::Value *condition = builder.CreateICmpNE(
      flag, llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 0));
  llvm::Value *pointerSelect =
      builder.CreateSelect(condition, rbx, rax, "register.pointer");
  llvm::Value *selected = builder.CreateLoad(
      llvm::Type::getInt64Ty(context), pointerSelect, "selected");
  builder.CreateStore(selected, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten = module.getFunction("select_pointer_user");
  bool ok = expect(rewritten != nullptr, "select pointer user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(countRegisterLoads(*rewritten, "RBX") == 0,
               "select pointer load left a raw RBX register load");
  ok &= expect(countRegisterLoads(*rewritten, "RAX") == 0,
               "select pointer load left a raw RAX register load");

  llvm::StoreInst *sinkStore = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == sink) {
      sinkStore = store;
    }
  }
  ok &= expect(sinkStore != nullptr, "select pointer sink store missing");
  if (sinkStore != nullptr) {
    auto *valueSelect =
        llvm::dyn_cast<llvm::SelectInst>(sinkStore->getValueOperand());
    ok &= expect(valueSelect != nullptr,
                 "select pointer load value did not become an SSA select");
    if (valueSelect != nullptr) {
      auto *trueValue =
          llvm::dyn_cast<llvm::ConstantInt>(valueSelect->getTrueValue());
      auto *falseValue =
          llvm::dyn_cast<llvm::ConstantInt>(valueSelect->getFalseValue());
      ok &= expect(trueValue != nullptr && falseValue != nullptr,
                   "select operands did not come from the SSA register writes");
      if (trueValue != nullptr && falseValue != nullptr) {
        ok &= expect(
            (trueValue->getZExtValue() == 0x11 &&
             falseValue->getZExtValue() == 0x22) ||
                (trueValue->getZExtValue() == 0x22 &&
                 falseValue->getZExtValue() == 0x11),
            "select operands do not match the RBX/RAX SSA writes");
      }
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after select pointer load test");
}

// 间接调用的输入通道即使值来自上一次调用（phi 汇合后被判成 clobber
// derived），只要调用点带 !notdec.indirect_inputs 声音槽，就不能被
// pruneClobberDerivedCallEvidence 误删；否则 Phase 3 会丢掉真实实参。
bool testIndirectInputEvidenceSurvivesClobberPrune() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-indirect-input-prune", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *targetSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "indirect_input_target");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *first = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "indirect_input_first",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "indirect_input_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *conditionValue =
      loadRegister(builder, rdi, "RDI", "prune.condition");
  builder.CreateCondBr(
      builder.CreateICmpNE(conditionValue, llvm::ConstantInt::get(i64Type, 0),
                           "prune.take"),
      left, right);

  builder.SetInsertPoint(left);
  builder.CreateCall(first);
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  storeRegister(builder, rdx, llvm::ConstantInt::get(i64Type, 7), "RDX");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *target = builder.CreateLoad(ptrType, targetSlot, "target.fp");
  llvm::CallInst *indirectCall = builder.CreateCall(voidType, target);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "indirect_input_user";
  hint.Block = "merge";
  hint.Occurrence = 0;
  hint.Indirect = true;
  hint.Params =
      std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{{"RDX", 64}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.CallsiteHints.push_back(hint);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  function = module.getFunction("indirect_input_user");
  bool ok = expect(function != nullptr, "indirect input user is missing");
  if (function == nullptr) {
    return false;
  }
  bool sawCallIn = false;
  bool sawMetadata = false;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (call == indirectCall) {
      sawMetadata = call->getMetadata("notdec.indirect_inputs") != nullptr;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info &&
        info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
        info->Global == rdx) {
      sawCallIn = true;
    }
  }
  ok &= expect(sawMetadata,
               "indirect call did not keep its !notdec.indirect_inputs slots");
  ok &= expect(sawCallIn,
               "indirect input call_in evidence was pruned as clobber-derived");
  return ok &&
         verifyOk(module, "module failed verifier after indirect prune test");
}

// emitLocalCallEvidence 也必须给间接调用的实参通道放行：低 32 位值由前驱块
// 计算，其中高 24 位夹带了上一次调用的 RDX.call_out，调用前又截断成 i8 再
// 零扩展。isCallClobberDerived 只看语法依赖会误判成“上次调用的残留”，不能
// 因此丢掉 RDX[0:32) 的 call_in 证据。
bool testIndirectInputLowBitsSurviveCallInClobberFilter() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-indirect-input-low-bits", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *targetSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_low32_target");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *first = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "mixed_low32_first",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_low32_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *condition =
      loadRegister(builder, rdi, "RDI", "mixed.condition");
  builder.CreateCondBr(
      builder.CreateICmpNE(condition, llvm::ConstantInt::get(i64Type, 0)),
      left, right);

  builder.SetInsertPoint(left);
  builder.CreateCall(first);
  // 编译器的 32 位 or edx, eax：高 24 位来自上一次调用的 RDX.call_out，低 8
  // 位才是本地布尔值。调用前再 movzx edx, dl。
  llvm::Value *postCall =
      loadRegister(builder, rdx, "RDX", "rdx.after_first");
  llvm::Value *high =
      builder.CreateLShr(postCall, llvm::ConstantInt::get(i64Type, 8),
                         "rdx.high");
  llvm::Value *high24 = builder.CreateShl(
      builder.CreateTrunc(high, i32Type, "rdx.high32"),
      llvm::ConstantInt::get(i32Type, 8), "rdx.high24");
  llvm::Value *localLow = builder.CreateZExt(
      builder.CreateICmpNE(condition, llvm::ConstantInt::get(i64Type, 0),
                           "rdx.local.flag"),
      i32Type, "rdx.local.low");
  llvm::Value *mixed =
      builder.CreateOr(high24, localLow, "rdx.mixed.low32");
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  storeRegister(builder, rdx, llvm::ConstantInt::get(i64Type, 7), "RDX");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *low32Phi = builder.CreatePHI(i32Type, 2, "rdx.low32.phi");
  low32Phi->addIncoming(mixed, left);
  low32Phi->addIncoming(llvm::ConstantInt::get(i32Type, 7), right);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdx->getType(), i32Type, 64, 32);
  llvm::Value *extended = builder.CreateZExt(
      builder.CreateTrunc(low32Phi, i8Type, "rdx.byte"), i32Type, "rdx.zext");
  builder.CreateCall(partialWrite32,
                     {rdx, extended, llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateCall(
      partialWrite32,
      {rdx, llvm::ConstantInt::get(i32Type, 0),
       llvm::ConstantInt::get(i64Type, 32)});
  llvm::Value *target =
      builder.CreateLoad(ptrType, targetSlot, "mixed.target.fp");
  llvm::CallInst *indirectCall = builder.CreateCall(voidType, target);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "mixed_low32_user";
  hint.Block = "merge";
  hint.Occurrence = 0;
  hint.Indirect = true;
  hint.Params =
      std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{{"RDX", 64}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.CallsiteHints.push_back(hint);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  function = module.getFunction("mixed_low32_user");
  bool ok = expect(function != nullptr, "mixed low32 function is missing");
  if (function == nullptr) {
    return false;
  }
  bool sawMetadata = false;
  bool sawLowCallIn = false;
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (call == indirectCall) {
      sawMetadata = call->getMetadata("notdec.indirect_inputs") != nullptr;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info &&
        info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
        info->Global == rdx && info->BitOffset == 0 && info->BitWidth == 32) {
      sawLowCallIn = true;
    }
  }
  ok &= expect(sawMetadata,
               "mixed low32 indirect call lost its input metadata");
  ok &= expect(sawLowCallIn,
               "RDX[0:32) call_in evidence was dropped as clobber-derived");
  return ok && verifyOk(
                    module,
                    "module failed verifier after mixed low32 indirect input");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testLocalBoundaryCallOut();
  ok &= testLocalStandardBitOps();
  ok &= testLocalWriteKeepsOtherRangeCallChain();
  ok &= testLocalCallInEvidence();
  ok &= testIndirectInputEvidenceSurvivesClobberPrune();
  ok &= testIndirectInputLowBitsSurviveCallInClobberFilter();
  ok &= testIgnoredStackPointerKeepsPlainLoad();
  ok &= testCanonicalizeRegisterPointerSelectLoad();
  return ok ? 0 : 1;
}
