#include "RegisterTestHarness.h"
#include "../lib/passes/register/RegisterModel.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"

#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "llvm/ADT/Twine.h"

#include <chrono>
#include <map>
#include <set>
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

// 汇总某函数里针对 global 的所有 call_in range 覆盖（寄存器坐标）。
llvm::APInt callInCoverage(llvm::Function &function,
                           llvm::GlobalVariable *global) {
  unsigned width = global->getValueType()->getScalarSizeInBits();
  llvm::APInt covered(width, 0);
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (!info ||
        info->Kind !=
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn ||
        info->Global != global) {
      continue;
    }
    covered |= llvm::APInt::getLowBitsSet(width, info->BitWidth)
                   .shl(info->BitOffset)
                   .zextOrTrunc(width);
  }
  return covered;
}

const notdec::bin2llvm::NativeRegisterDemandShapeFacts *
functionShape(const notdec::bin2llvm::NativeRegisterDemandSummary &summary,
              llvm::StringRef name) {
  for (const auto &shape : summary.Shapes) {
    if (shape.FunctionName == name) {
      return &shape;
    }
  }
  return nullptr;
}

std::string maskHex(const llvm::APInt &mask) {
  if (mask.getBitWidth() == 0 || mask.isZero()) {
    return "0x0";
  }
  llvm::SmallVector<char, 32> text;
  mask.toStringUnsigned(text, 16);
  return "0x" + std::string(text.begin(), text.end());
}

unsigned countRegisterReadsOfGlobal(const llvm::Function &function,
                                    llvm::GlobalVariable *global) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == global) {
        ++count;
      }
      continue;
    }
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> partial =
          notdec::bin2llvm::parseNativeRegisterPartialRead(*call);
      if (partial && partial->Global == global) {
        ++count;
      }
    }
  }
  return count;
}

// 构造 FUN_222900 经典条件 PHI 形态：
//   entry: %reg = entry; br cond ? join : compute
//   compute: %local = load ...; br join
//   join: %phi = phi [ %reg, entry ], [ %local, compute ]; store (trunc %phi)
llvm::Function *buildConditionalPhiEntryCallee(
    llvm::Module &module, const std::string &name,
    llvm::GlobalVariable *reg, llvm::GlobalVariable *condition,
    llvm::GlobalVariable *localSource, llvm::GlobalVariable *sink) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, name, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", callee);
  llvm::BasicBlock *compute =
      llvm::BasicBlock::Create(context, "compute", callee);
  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *regEntry = notdec::bin2llvm::createNativeRegisterBoundary(
      entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, reg,
      i64, 64, 0, nullptr, "reg.entry");
  llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
  entryBuilder.CreateCondBr(take, join, compute);
  llvm::IRBuilder<> computeBuilder(compute);
  llvm::Value *local = computeBuilder.CreateLoad(i64, localSource, "local");
  computeBuilder.CreateBr(join);
  llvm::IRBuilder<> joinBuilder(join);
  llvm::PHINode *phi = joinBuilder.CreatePHI(i64, 2, "reg.phi");
  phi->addIncoming(regEntry, entry);
  phi->addIncoming(local, compute);
  llvm::Value *low = joinBuilder.CreateTrunc(phi, i32, "reg.low");
  joinBuilder.CreateStore(low, sink);
  joinBuilder.CreateRetVoid();
  return callee;
}

// 覆盖局部 SSA 写出的 !notdec.register.summary 里某个寄存器的 Phase 1
// 结构效应掩码，用来精确构造"原始入口读为零/只有低位"的场景。
void overrideRegisterSummaryMasks(llvm::Function &function,
                                  llvm::StringRef unitName,
                                  const llvm::APInt &mayUseEntryMask,
                                  const llvm::APInt &mayBeEntryMask,
                                  const llvm::APInt &mayBeDefinedMask) {
  llvm::LLVMContext &context = function.getContext();
  std::vector<llvm::Metadata *> units;
  if (llvm::MDNode *summary =
          function.getMetadata("notdec.register.summary")) {
    for (const llvm::MDOperand &operand : summary->operands()) {
      auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
      if (node == nullptr) {
        continue;
      }
      llvm::StringRef name;
      for (const llvm::MDOperand &field : node->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(field.get());
        if (text != nullptr && text->getString().starts_with("name=")) {
          name = text->getString().drop_front(5);
          break;
        }
      }
      if (name != unitName) {
        units.push_back(node);
      }
    }
  }
  auto booleanField = [](llvm::StringRef name, const llvm::APInt &mask) {
    return (name + (mask.isZero() ? "=false" : "=true")).str();
  };
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "name=" + unitName.str()),
      llvm::MDString::get(context,
                          booleanField("may_use_entry", mayUseEntryMask)),
      llvm::MDString::get(
          context, "may_use_entry_mask=" + maskHex(mayUseEntryMask)),
      llvm::MDString::get(context,
                          booleanField("may_be_entry", mayBeEntryMask)),
      llvm::MDString::get(
          context, "may_be_entry_mask=" + maskHex(mayBeEntryMask)),
      llvm::MDString::get(context,
                          booleanField("may_be_defined", mayBeDefinedMask)),
      llvm::MDString::get(
          context, "may_be_defined_mask=" + maskHex(mayBeDefinedMask)),
      llvm::MDString::get(context, "live_out=false"),
  };
  units.push_back(llvm::MDNode::get(context, fields));
  function.setMetadata("notdec.register.summary",
                       llvm::MDNode::get(context, units));
}

// 测试 ABI：R12-R15 与 RBX/RBP 同为 Unaffected，整数输入含 R8/R9。
void attachR14TestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__demand_r14_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  for (const char *name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name;
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);
  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "RAX";
  abi.Effects.push_back(killed);
  for (const char *name : {"RBX", "RBP", "R12", "R13", "R14", "R15"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind =
        notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind =
        notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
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

// 返回槽单向扩展的拒绝路径：callee 从未读过入口 RAX（分支 A 不写、分支 B
// 写），调用者只观察返回值。Phase 1 因此不会为 RAX 建 call_in；Phase 2 也
// 不能通过 ReturnEntryMask 单边把 RAX 塞进 EntryDemanded，否则会凭空造出
// %RAX.arg 并污染所有调用点。
bool testReturnEntryDoesNotFabricateParamWithoutEntryUseOrCallIn() {
  llvm::LLVMContext context;
  llvm::Module module("demand-return-entry-unclosed", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "callee_condition");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "entryless_callee",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::BasicBlock *written =
      llvm::BasicBlock::Create(context, "written", callee);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", callee);
  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *take = entryBuilder.CreateLoad(
      llvm::Type::getInt1Ty(context), condition, "take");
  entryBuilder.CreateCondBr(take, written, merge);
  llvm::IRBuilder<> writtenBuilder(written);
  storeRegister(writtenBuilder, rax, llvm::ConstantInt::get(i64, 7), "RAX");
  writtenBuilder.CreateBr(merge);
  llvm::IRBuilder<> mergeBuilder(merge);
  mergeBuilder.CreateRetVoid();

  auto *callerType = llvm::FunctionType::get(i64, {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::InternalLinkage, "entryless_root",
      module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  callerBuilder.CreateCall(callee);
  llvm::Value *returned = loadRegister(callerBuilder, rax, "RAX", "returned");
  callerBuilder.CreateRet(returned);

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  // 精确构造 FUN_64800 类事实：体内从未读 RAX，但可能定义它、且返回槽里
  // 未写路径的入口值仍可能到达出口。
  overrideRegisterSummaryMasks(
      *module.getFunction("entryless_callee"), "RAX", llvm::APInt(64, 0),
      llvm::APInt::getAllOnes(64), llvm::APInt::getAllOnes(64));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  bool ok = true;
  ok &= expect(callInCoverage(*caller, rax).isZero(),
               "test setup: entryless callee unexpectedly got call_in(@RAX)");
  const auto *calleeFacts = functionFacts(summary, "entryless_callee");
  ok &= expect(calleeFacts != nullptr, "entryless callee facts missing");
  if (calleeFacts != nullptr) {
    const auto *raxFacts = registerFacts(*calleeFacts, "RAX");
    ok &= expect(raxFacts != nullptr, "entryless callee RAX facts missing");
    ok &= expect(raxFacts != nullptr && !raxFacts->LiveOut.isZero(),
                 "caller-observed return no longer marks callee RAX live-out");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->EntryDemanded, 64, 0),
                 "ReturnEntry fabricated an entry parameter without call_in");
  }
  ok &= expect(summary.MissingEntryChannelBits == 0,
               "unclosed ReturnEntry reported a missing call_in channel");
  const auto *calleeShape = functionShape(summary, "entryless_callee");
  ok &= expect(calleeShape != nullptr, "entryless callee shape missing");
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ParamWidths.count("RAX") == 0,
               "entryless callee shape contains a fabricated RAX parameter");
  return ok &&
         verifyOk(module, "module failed verifier after unclosed ReturnEntry");
}

// 返回槽单向扩展的闭合路径：callee 入口读 RAX 低 32 位（原始
// MayUseEntryMask 非零），高位只作为返回透传；调用点有完整的 call_in(@RAX)
// range。此时 ReturnEntry 位可以闭合进 EntryDemanded 并成为入口形参。
bool testReturnEntryExtendsParamWhenCallInChannelExists() {
  llvm::LLVMContext context;
  llvm::Module module("demand-return-entry-closed", context);
  attachTestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "entryless_sink");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "closed_condition");
  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i32, 64, 32);

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "closed_callee", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::BasicBlock *written =
      llvm::BasicBlock::Create(context, "written", callee);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", callee);
  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *low = entryBuilder.CreateCall(
      partialRead32, {rax, llvm::ConstantInt::get(i64, 0)}, "entry.eax");
  entryBuilder.CreateStore(low, sink);
  llvm::Value *take = entryBuilder.CreateLoad(
      llvm::Type::getInt1Ty(context), condition, "take");
  entryBuilder.CreateCondBr(take, written, merge);
  llvm::IRBuilder<> writtenBuilder(written);
  storeRegister(writtenBuilder, rax, llvm::ConstantInt::get(i64, 0x12345000),
                "RAX");
  writtenBuilder.CreateBr(merge);
  llvm::IRBuilder<> mergeBuilder(merge);
  mergeBuilder.CreateRetVoid();

  auto *callerType = llvm::FunctionType::get(i64, {}, false);
  llvm::Function *caller = llvm::Function::Create(
      callerType, llvm::GlobalValue::InternalLinkage, "closed_root", module);
  llvm::IRBuilder<> callerBuilder(
      llvm::BasicBlock::Create(context, "entry", caller));
  callerBuilder.CreateCall(callee);
  llvm::Value *returned = loadRegister(callerBuilder, rax, "RAX", "returned");
  callerBuilder.CreateRet(returned);

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  // 原始入口读只有低 32 位；高 32 位只能通过 ReturnEntry + 完整 call_in
  // 通道闭合（调用点的 call_in range 覆盖整个 64 位）。
  overrideRegisterSummaryMasks(
      *module.getFunction("closed_callee"), "RAX",
      llvm::APInt(64, 0xffffffffULL), llvm::APInt::getAllOnes(64),
      llvm::APInt::getAllOnes(64));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  bool ok = true;
  ok &= expect(callInCoverage(*caller, rax).isAllOnes(),
               "test setup: caller lacks a complete call_in(@RAX) channel");
  const auto *calleeFacts = functionFacts(summary, "closed_callee");
  ok &= expect(calleeFacts != nullptr, "closed callee facts missing");
  if (calleeFacts != nullptr) {
    const auto *raxFacts = registerFacts(*calleeFacts, "RAX");
    ok &= expect(raxFacts != nullptr, "closed callee RAX facts missing");
    ok &= expect(raxFacts != nullptr && !raxFacts->LiveOut.isZero(),
                 "closed callee RAX live-out missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->EntryDemanded, 64, ~0ULL),
                 "ReturnEntry bits were not closed into EntryDemanded");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->ReturnEntry, 64, ~0ULL),
                 "closed ReturnEntry bits missing from demand facts");
  }
  ok &= expect(summary.MissingEntryChannelBits == 0,
               "closed ReturnEntry still reported a missing call_in channel");
  const auto *calleeShape = functionShape(summary, "closed_callee");
  ok &= expect(calleeShape != nullptr, "closed callee shape missing");
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ParamWidths.count("RAX") != 0 &&
                   calleeShape->ParamWidths.at("RAX") == 64,
               "closed ReturnEntry bits did not become a RAX parameter");
  return ok &&
         verifyOk(module, "module failed verifier after closed ReturnEntry");
}

// Add/Sub/Mul 的低位进位会决定结果的高位：即使上层只观察
// `(ret + 4095) & -4096` 的 bit 12..63，操作数 bit 0..11 的进位也必须被
// 传播，否则 callee 的 LiveOut 只剩高 52 位，返回槽会被误判为中段读。
bool testAddSubMulPropagatesCarryDemandedBits() {
  llvm::LLVMContext context;
  llvm::Module module("demand-add-sub-mul-carry", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "carry_sink");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  auto buildPair = [&](llvm::StringRef name,
                       llvm::Instruction::BinaryOps opcode) {
    llvm::Function *callee = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        (name + "_callee").str(), module);
    llvm::IRBuilder<> calleeBuilder(
        llvm::BasicBlock::Create(context, "entry", callee));
    storeRegister(calleeBuilder, rax,
                  llvm::ConstantInt::get(i64, 0x12345000), "RAX");
    calleeBuilder.CreateRetVoid();

    llvm::Function *caller = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        (name + "_caller").str(), module);
    llvm::IRBuilder<> callerBuilder(
        llvm::BasicBlock::Create(context, "entry", caller));
    callerBuilder.CreateCall(callee);
    llvm::Value *returned = loadRegister(callerBuilder, rax, "RAX", "returned");
    llvm::Value *sum = callerBuilder.CreateBinOp(
        opcode, returned, llvm::ConstantInt::get(i64, 4095), "sum");
    llvm::Value *aligned = callerBuilder.CreateAnd(
        sum, llvm::ConstantInt::get(i64, -4096LL), "page.aligned");
    callerBuilder.CreateStore(aligned, sink);
    callerBuilder.CreateRetVoid();

    // caller 自己也要有调用者：否则顶层函数的 ABI 返回槽会把 RAX 全宽当成
    // live-out，掩盖 Add/Sub/Mul 进位传播本身的效果。
    llvm::Function *root = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        (name + "_root").str(), module);
    llvm::Function *rootTail = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage,
        (name + "_root_tail").str(), module);
    llvm::IRBuilder<> rootBuilder(
        llvm::BasicBlock::Create(context, "entry", root));
    rootBuilder.CreateCall(caller);
    // 顶层函数的 ABI 返回槽会把 RAX 全宽标成 live-out。最后一条调用是外部
    // 函数，出口 RAX 状态挂在它上面，不会沿着 caller 的 call_out 反向污染
    // callee 的 LiveOut。
    rootBuilder.CreateCall(rootTail);
    rootBuilder.CreateRetVoid();
  };

  buildPair("add_carry", llvm::Instruction::Add);
  buildPair("sub_carry", llvm::Instruction::Sub);
  buildPair("mul_carry", llvm::Instruction::Mul);

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  bool ok = true;
  for (llvm::StringRef name : {"add_carry", "sub_carry", "mul_carry"}) {
    const auto *facts =
        functionFacts(summary, (name + "_callee").str());
    ok &= expect(facts != nullptr, "carry operation callee facts missing");
    const auto *raxFacts =
        facts == nullptr ? nullptr : registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "carry operation RAX facts missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->LiveOut, 64, ~0ULL),
                 "Add/Sub/Mul did not propagate low carry bits to LiveOut");
  }
  return ok &&
         verifyOk(module, "module failed verifier after carry propagation");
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

// Phase 2 未逃逸帧槽使用闭包：
// - 只被存进帧槽、槽从未被 load 的 callee-saved 入口值不产生形参；
// - 同偏移有被观察 load 时，反向传播到 store 的 value；
// - 槽是已知外部调用点的传出栈实参时，也从调用点观察 store 的 value。
bool testNonEscapingFrameUseClosure() {
  llvm::LLVMContext context;
  llvm::Module module("demand-frame-closure", context);
  module.setDataLayout("e-p:32:32");
  attachI386StackTestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  (void)createRegisterGlobal(module, "ESP", i32, 0, 4);
  llvm::GlobalVariable *ebx =
      createRegisterGlobal(module, "EBX", i32, 0, 4);
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::Function *exitDecl = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "exit", module);
  (void)exitDecl;

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto buildFunction = [&](llvm::StringRef name, bool observedLoad,
                           bool outgoingStackArg) -> llvm::Function * {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *entryEbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, ebx, i32,
        32, 0, nullptr, "EBX.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32),
                             nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frame->getAllocatedType(), frame,
        {builder.getInt64(0), builder.getInt64(0)}, "frame.slot");
    builder.CreateStore(entryEbx, slot);
    if (observedLoad) {
      llvm::Value *reloaded = builder.CreateLoad(i32, slot, "frame.reload");
      builder.CreateStore(reloaded, sink);
    }
    if (outgoingStackArg) {
      builder.CreateCall(exitDecl);
      builder.CreateRetVoid();
    } else {
      builder.CreateRetVoid();
    }
    return function;
  };

  buildFunction("frame_unread", false, false);
  buildFunction("frame_observed_load", true, false);
  buildFunction("frame_outgoing_arg", false, true);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto ebxDemand = [&](llvm::StringRef name, uint64_t expected,
                       const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "frame closure function facts missing")) {
      return false;
    }
    const auto *ebxFacts = registerFacts(*facts, "EBX");
    if (!expect(ebxFacts != nullptr, "frame closure EBX facts missing")) {
      return false;
    }
    return expect(maskEquals(ebxFacts->EntryDemanded, 32, expected), message);
  };

  bool ok = true;
  ok &= ebxDemand("frame_unread", 0,
                  "unread frame slot store demanded a callee-saved entry value");
  ok &= ebxDemand("frame_observed_load", 0xffffffffULL,
                  "observed frame load did not propagate to its store value");
  ok &= ebxDemand("frame_outgoing_arg", 0xffffffffULL,
                  "outgoing stack argument store was not observed at the call");
  return ok &&
         verifyOk(module, "module failed verifier after frame closure demand");
}

// ptrtoint 派生的帧地址经 call_in 交给外部 callee 时，该帧已经逃逸，不能再按
// 未逃逸帧槽跳过它的 store：写入该帧的入口值必须进入被观察位并成为入口形参，
// 即使函数内没有对该偏移的 load。
bool testPtrToIntDerivedFrameEscape() {
  llvm::LLVMContext context;
  llvm::Module module("demand-ptrtoint-frame-escape", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::Function *external = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "external_callee", module);
  (void)external;

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "ptrtoint_escape", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi, i64,
      64, 0, nullptr, "RDI.entry");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {builder.getInt64(0), builder.getInt64(0)}, "frame.slot");
  builder.CreateStore(entryRdi, slot);
  // 帧地址经 ptrtoint -> add 变成整数，再作为调用点 RDI 的值交给外部 callee。
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  llvm::Value *derived =
      builder.CreateAdd(frameInt, builder.getInt64(8), "frame.int.slot");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi, i64,
      64, 0, derived, "RDI.call_in", /*callsiteId=*/1);
  llvm::CallInst *call = builder.CreateCall(external, {derived});
  notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "ptrtoint_escape");
  bool ok = expect(facts != nullptr, "ptrtoint escape function facts missing");
  if (facts != nullptr) {
    const auto *rdiFacts = registerFacts(*facts, "RDI");
    ok &= expect(rdiFacts != nullptr, "ptrtoint escape RDI facts missing");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "escaping frame store no longer observed the RDI entry value");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryObserved, 64, ~0ULL),
                 "escaping frame store was not recorded as observed");
  }
  const notdec::bin2llvm::NativeRegisterDemandShapeFacts *shape = nullptr;
  for (const auto &candidate : summary.Shapes) {
    if (candidate.FunctionName == "ptrtoint_escape") {
      shape = &candidate;
    }
  }
  ok &= expect(shape != nullptr, "ptrtoint escape demand shape missing");
  ok &= expect(shape != nullptr && shape->Params == 1 &&
                   shape->ParamWidths.count("RDI") != 0 &&
                   shape->ParamWidths.at("RDI") == 64,
               "escaping frame store did not turn RDI into an entry parameter");
  return ok &&
         verifyOk(module, "module failed verifier after ptrtoint frame escape");
}

// 间接调用目标操作数：目标来自入口寄存器时，调用点必须观察该操作数，否则
// 目标寄存器的入口活跃性为空，函数指针形参会在 Phase 2/3 丢失并留下
// `inttoptr %RCX.entry` 的寄存器读。
bool testIndirectCallTargetOperandDemandsEntryParam() {
  llvm::LLVMContext context;
  llvm::Module module("demand-indirect-target", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "RSP");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "indirect_target_user",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryRcx = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rcx, i64,
      64, 0, nullptr, "RCX.entry");
  llvm::Value *target =
      builder.CreateIntToPtr(entryRcx, builder.getPtrTy(), "callback.target");
  builder.CreateCall(voidType, target);
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "RCX", llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "indirect_target_user");
  bool ok = expect(facts != nullptr, "indirect target function facts missing");
  if (facts != nullptr) {
    const auto *rcxFacts = registerFacts(*facts, "RCX");
    ok &= expect(rcxFacts != nullptr, "indirect target RCX facts missing");
    ok &= expect(rcxFacts != nullptr &&
                     maskEquals(rcxFacts->EntryDemanded, 64, ~0ULL),
                 "indirect call target operand did not demand the entry value");
  }
  return ok &&
         verifyOk(module, "module failed verifier after indirect target");
}

// 常量乘数的尾随零位：`(x >> 8) * -256` 的结果低 8 位恒为零，只观察结果的
// 低 32 位时，x 的 bit 32..39 不应被观察。奇数常量与非常量乘数仍按进位从
// bit 0 连续观察。
bool testMulByConstantTrailingZerosNarrowsDemand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-mul-trailing-zeros", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mul_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto build = [&](llvm::StringRef name, bool trailingZeroMultiplier,
                   bool nonConstant) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rcx, i64,
        64, 0, nullptr, "RCX.entry");
    llvm::Value *shifted = builder.CreateLShr(
        entry, llvm::ConstantInt::get(i64, 8), "shifted");
    llvm::Value *low = builder.CreateTrunc(shifted, i32, "low");
    llvm::Value *product = nullptr;
    if (nonConstant) {
      product = builder.CreateMul(low, low, "product");
    } else {
      uint64_t multiplier = trailingZeroMultiplier ? 0xffffff00ULL : 3ULL;
      product = builder.CreateMul(low,
                                  llvm::ConstantInt::get(i32, multiplier),
                                  "product");
    }
    builder.CreateStore(product, sink);
    builder.CreateRetVoid();
    overrideRegisterSummaryMasks(*function, "RCX",
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt(64, 0), llvm::APInt(64, 0));
  };

  build("mul_trailing_zeros", true, false);
  build("mul_odd_constant", false, false);
  build("mul_non_constant", false, true);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto entryDemand = [&](llvm::StringRef name, uint64_t expected,
                         const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "mul function facts missing")) {
      return false;
    }
    const auto *rcxFacts = registerFacts(*facts, "RCX");
    if (!expect(rcxFacts != nullptr, "mul RCX facts missing")) {
      return false;
    }
    return expect(maskEquals(rcxFacts->EntryDemanded, 64, expected), message);
  };

  bool ok = true;
  ok &= entryDemand("mul_trailing_zeros", 0xffffff00ULL,
                    "mul by -256 still observed bits 32..39 of the entry value");
  ok &= entryDemand("mul_odd_constant", 0xffffffff00ULL,
                    "mul by an odd constant no longer propagates low carry bits");
  ok &= entryDemand("mul_non_constant", 0xffffffff00ULL,
                    "mul by a non-constant no longer propagates low carry bits");
  return ok && verifyOk(module, "module failed verifier after mul narrowing");
}

// 根函数返回槽：结构效应事实里入口 RAX 低字节可以原样到达出口、且从未被
// 读，说明存在一条完全未写返回寄存器的正常 ret 路径，该根函数是 void，不能
// 注入 ABI 返回槽的出口活跃性。对照组低字节必被定值，仍要注入。
bool testRootFunctionWithUnwrittenReturnPathSkipsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-return-liveness", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "root_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *release = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "root_release", module);
  (void)release;

  auto buildRoot = [&](llvm::StringRef name) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *releaseBlock =
        llvm::BasicBlock::Create(context, "release", function);
    llvm::BasicBlock *exit =
        llvm::BasicBlock::Create(context, "exit", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *take = builder.CreateLoad(
        llvm::Type::getInt1Ty(context), condition, "take");
    builder.CreateCondBr(take, releaseBlock, exit);
    llvm::IRBuilder<> releaseBuilder(releaseBlock);
    releaseBuilder.CreateCall(release);
    releaseBuilder.CreateBr(exit);
    llvm::IRBuilder<> exitBuilder(exit);
    exitBuilder.CreateRetVoid();
    return function;
  };

  llvm::Function *voidRoot = buildRoot("unwritten_void_root");
  llvm::Function *boolRoot = buildRoot("bool_root");
  // void 析构：RAX 从未被读，未定值的入口低字节可以到达出口；另一分支调用
  // 释放函数时 RAX 被 clobber，所以 MayBeDefined 非零。
  overrideRegisterSummaryMasks(*voidRoot, "RAX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));
  // bool 根函数：低字节必被定值，不满足“未写返回寄存器”的判据；但入口
  // [8:32) 是未写垃圾，按判据 A 只保留低 8 位返回活跃性。
  overrideRegisterSummaryMasks(*boolRoot, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0xffffffffffffff00ULL),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto liveOut = [&](llvm::StringRef name, uint64_t expected,
                     const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "root function facts missing")) {
      return false;
    }
    const auto *raxFacts = registerFacts(*facts, "RAX");
    if (!expect(raxFacts != nullptr, "root RAX facts missing")) {
      return false;
    }
    return expect(maskEquals(raxFacts->LiveOut, 64, expected), message);
  };

  bool ok = true;
  ok &= liveOut("unwritten_void_root", 0,
                "void root with an unwritten return path got ABI return live-out");
  ok &= liveOut("bool_root", 0xff,
                "bool root upper garbage was not narrowed to i8");
  return ok &&
         verifyOk(module, "module failed verifier after root return liveness");
}

// 帧地址参与比较只产生 i1，不构成逃逸。帧未逃逸时，未被 load 的序言保存
// 不属于初始观察值，callee-saved 入口值不应进入入口活跃性。
bool testFrameICmpDoesNotCauseFrameEscape() {
  llvm::LLVMContext context;
  llvm::Module module("demand-frame-icmp", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)createRegisterGlobal(module, "RSP");
  auto *flag = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_cmp_flag");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "frame_icmp_only", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx, i64,
      64, 0, nullptr, "RBX.entry");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot =
      builder.CreateInBoundsGEP(builder.getInt8Ty(), frame, {builder.getInt64(8)},
                                "frame.slot");
  builder.CreateStore(entryRbx, slot);
  llvm::Value *limit =
      builder.CreateIntToPtr(builder.getInt64(-25), builder.getPtrTy(),
                             "frame.limit");
  llvm::Value *outside =
      builder.CreateICmpUGT(frame, limit, "frame.outside");
  builder.CreateStore(outside, flag);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "frame_icmp_only");
  bool ok = expect(facts != nullptr, "frame icmp function facts missing");
  if (facts != nullptr) {
    const auto *rbxFacts = registerFacts(*facts, "RBX");
    ok &= expect(rbxFacts != nullptr, "frame icmp RBX facts missing");
    ok &= expect(rbxFacts != nullptr &&
                     maskEquals(rbxFacts->EntryDemanded, 64, 0),
                 "frame comparison made the dead prologue save observable");
  }
  return ok && verifyOk(module, "module failed verifier after frame icmp");
}

// 逃逸帧上的 callee-saved 序言保存：整宽入口节点 + ABI Unaffected + 结构
// 效应事实证明纯保存/恢复 + 没有同区间的 ptrtoint，跳过该保存；作为对照，
// 普通入口参数 RDI 存进同一逃逸帧仍必须被观察。
bool testEscapedFrameSkipsProvenCalleeSavedPrologueStore() {
  llvm::LLVMContext context;
  llvm::Module module("demand-escaped-frame-prologue", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::Function *sink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "escaped_frame_sink", module);
  (void)sink;
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "escaped_frame_prologue",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx, i64,
      64, 0, nullptr, "RBX.entry");
  llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi, i64,
      64, 0, nullptr, "RDI.entry");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *savedRbx =
      builder.CreateInBoundsGEP(builder.getInt8Ty(), frame, {builder.getInt64(8)},
                                "frame.saved_rbx");
  builder.CreateStore(entryRbx, savedRbx);
  llvm::Value *savedRdi = builder.CreateInBoundsGEP(
      builder.getInt8Ty(), frame, {builder.getInt64(16)}, "frame.saved_rdi");
  builder.CreateStore(entryRdi, savedRdi);
  // 偏移 0 的局部缓冲区经 ptrtoint 交给外部函数，整帧因此逃逸。
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  builder.CreateCall(sink, {frameInt});
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "RBX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "escaped_frame_prologue");
  bool ok = expect(facts != nullptr, "escaped frame function facts missing");
  if (facts != nullptr) {
    const auto *rbxFacts = registerFacts(*facts, "RBX");
    const auto *rdiFacts = registerFacts(*facts, "RDI");
    ok &= expect(rbxFacts != nullptr, "escaped frame RBX facts missing");
    ok &= expect(rdiFacts != nullptr, "escaped frame RDI facts missing");
    ok &= expect(rbxFacts != nullptr &&
                     maskEquals(rbxFacts->EntryDemanded, 64, 0),
                 "proven callee-saved prologue store was observed on an escaped frame");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "ordinary parameter store on an escaped frame was not observed");
  }
  return ok &&
         verifyOk(module, "module failed verifier after escaped frame prologue");
}

// 正例 3 / 负例 4 的公共构造：逃逸帧上的 R14 已证保留序言保存，入口低
// 32 位在别处被语义使用（trunc 后存全局）。正例的保存槽全函数无 load，
// 死保存必须跳过，EntryObserved 只含低 32 位；负例同槽有语义 load 读出
// 64 位存入全局，不得跳过，高 32 位必须仍进入 EntryObserved。
bool runEscapedR14LowByteCase(bool withOverlappingLoad,
                              uint64_t expectedObserved,
                              const char *observedMessage) {
  llvm::LLVMContext context;
  llvm::Module module("demand-escaped-r14-lowbyte", context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  (void)createRegisterGlobal(module, "RSP");
  auto *lowSink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "r14_low_sink");
  auto *loadSink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "r14_frame_load_sink");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
      "escaped_r14_sink",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "escaped_r14_lowbyte",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryR14 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r14, i64,
      64, 0, nullptr, "R14.entry");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot =
      builder.CreateInBoundsGEP(builder.getInt8Ty(), frame, {builder.getInt64(8)},
                                "frame.saved_r14");
  builder.CreateStore(entryR14, slot);
  llvm::Value *low =
      builder.CreateTrunc(entryR14, i32, "r14.low");
  builder.CreateStore(low, lowSink);
  if (withOverlappingLoad) {
    llvm::Value *loaded =
        builder.CreateLoad(i64, slot, "r14.from_frame");
    builder.CreateStore(loaded, loadSink);
  }
  // 偏移 0 的 ptrtoint 只使整帧逃逸，不落在保存槽 [8,16) 内。
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  builder.CreateCall(escapeSink, {frameInt});
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "R14",
                               llvm::APInt(64, 0xffffffffULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "escaped_r14_lowbyte");
  bool ok = expect(facts != nullptr, "escaped R14 function facts missing");
  if (facts != nullptr) {
    const auto *r14Facts = registerFacts(*facts, "R14");
    ok &= expect(r14Facts != nullptr, "escaped R14 facts missing");
    ok &= expect(r14Facts != nullptr &&
                     maskEquals(r14Facts->EntryObserved, 64, expectedObserved),
                 observedMessage);
    // 本函数是无内部调用者的 sole-root，其 R14 (Abi.Unaffected) 入口
    // 需求按回调根护栏不得提升为 EntryDemanded（见负例 6）；本例核心
    // 断言仍是 EntryObserved 的窄化（低 32 位 vs 全宽）。
    ok &= expect(r14Facts != nullptr &&
                     maskEquals(r14Facts->EntryDemanded, 64, 0),
                 "escaped R14 sole-root entry demanded mask was promoted");
  }
  return ok && verifyOk(module, "module failed verifier after escaped R14 case");
}

// 正例 3：已证保留 R14 低 32 位被使用、序言保存槽无重叠 load → 死保存
// 跳过，EntryObserved 仅低 32 位（无高 32 位 gap 拼装来源）。
bool testEscapedR14LowByteDeadPrologueStoreSkipped() {
  return runEscapedR14LowByteCase(
      /*withOverlappingLoad=*/false, 0xffffffffULL,
      "dead R14 prologue store pulled high 32 bits into EntryObserved");
}

// 负例 4（Soundness 护栏）：同一保存槽存在语义 load → 不得跳过该 store，
// 高 32 位仍进入 EntryObserved。
bool testEscapedR14LowBytePrologueStoreKeptWhenLoaded() {
  return runEscapedR14LowByteCase(
      /*withOverlappingLoad=*/true, ~0ULL,
      "loaded R14 prologue store lost its high 32 EntryObserved bits");
}

// 拆分重组 callee-saved 序言保存的公共构造：逃逸帧 frame+8 保存
//   or (shl (zext entry@32(@RegH), 32), (zext entry@0(@R15)))
// 保存槽本身没有 ptrtoint 逃逸，默认没有重叠 load。withLowUse 时额外把
// entry@0 低 32 位语义存入全局（FUN_1f8ca0 形态）；withCaller 时添加一个
// 内部调用者并用本地常量 call_in 闭合 Abi.Unaffected 防放大护栏，便于在
// 负例直接断言 EntryDemanded 非零。mixedR14High 把高位段换成 @R14 以验证
// 混合不同寄存器必须拒绝。
bool runEscapedSplitCalleeSavedPrologueCase(
    const char *moduleName, const char *functionName,
    const llvm::APInt &r15MayUseEntry, const llvm::APInt &r15MayBeDefined,
    bool withLowUse, bool mixedR14High, bool withOverlappingLoad,
    bool withCaller, bool expectSkipped, bool requireNonZeroDemanded,
    uint64_t expectedObservedR15, const char *observedMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  llvm::GlobalVariable *r14 =
      mixedR14High ? createRegisterGlobal(module, "R14") : nullptr;
  (void)createRegisterGlobal(module, "RSP");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
      "escaped_split_r15_sink",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
  llvm::GlobalVariable *lowSink = nullptr;
  llvm::GlobalVariable *loadSink = nullptr;
  if (withLowUse) {
    lowSink = new llvm::GlobalVariable(
        module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "escaped_split_r15_low_sink");
  }
  if (withOverlappingLoad) {
    loadSink = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "escaped_split_r15_load_sink");
  }
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::GlobalVariable *highGlobal = mixedR14High ? r14 : r15;
  llvm::Value *entryHigh = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, highGlobal,
      i32, 32, 32, nullptr,
      mixedR14High ? "R14.high.entry" : "R15.high.entry");
  llvm::Value *entryLow = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r15, i32,
      32, 0, nullptr, "R15.low.entry");
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(builder.getInt8Ty(), 32), nullptr,
      "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *highWide = builder.CreateZExt(entryHigh, i64, "R15.high.ext");
  llvm::Value *highShifted = builder.CreateShl(
      highWide, llvm::ConstantInt::get(i64, 32), "R15.high.shl");
  llvm::Value *lowWide = builder.CreateZExt(entryLow, i64, "R15.low.ext");
  llvm::Value *assembled =
      builder.CreateOr(highShifted, lowWide, "R15.reassembled");
  llvm::Value *slot = builder.CreateInBoundsGEP(
      builder.getInt8Ty(), frame, {builder.getInt64(8)}, "frame.saved_r15");
  builder.CreateStore(assembled, slot);
  if (withLowUse) {
    llvm::Value *low = builder.CreateTrunc(entryLow, i32, "R15.low.trunc");
    builder.CreateStore(low, lowSink);
  }
  if (withOverlappingLoad) {
    llvm::Value *loaded = builder.CreateLoad(i64, slot, "R15.from_frame");
    builder.CreateStore(loaded, loadSink);
  }
  // 偏移 0 的 ptrtoint 只使整帧逃逸，不落在保存槽 [8,16) 内。
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  builder.CreateCall(escapeSink, {frameInt});
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "R15", r15MayUseEntry,
                               llvm::APInt::getAllOnes(64), r15MayBeDefined);
  if (mixedR14High) {
    overrideRegisterSummaryMasks(*function, "R14", llvm::APInt(64, 0),
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt(64, 0));
  }
  if (withCaller) {
    llvm::Function *caller = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        (std::string(functionName) + "_caller").c_str(), module);
    llvm::IRBuilder<> callerBuilder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *zero = llvm::ConstantInt::get(i64, 0);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callerBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
        r15, i64, 64, 0, zero, "R15.call_in", /*callsiteId=*/1);
    if (mixedR14High) {
      notdec::bin2llvm::createNativeRegisterBoundary(
          callerBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
          r14, i64, 64, 0, zero, "R14.call_in", /*callsiteId=*/1);
    }
    llvm::CallInst *call = callerBuilder.CreateCall(function);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    callerBuilder.CreateRetVoid();
    overrideRegisterSummaryMasks(*caller, "R15",
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt(64, 0));
    if (mixedR14High) {
      overrideRegisterSummaryMasks(*caller, "R14",
                                   llvm::APInt::getAllOnes(64),
                                   llvm::APInt::getAllOnes(64),
                                   llvm::APInt(64, 0));
    }
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, observedMessage);
  if (facts != nullptr) {
    const auto *r15Facts = registerFacts(*facts, "R15");
    ok &= expect(r15Facts != nullptr, "split callee-saved R15 facts missing");
    if (r15Facts != nullptr) {
      ok &= expect(maskEquals(r15Facts->EntryObserved, 64, expectedObservedR15),
                   observedMessage);
      if (expectSkipped) {
        ok &= expect(r15Facts->EntryDemanded.getBitWidth() == 64 &&
                         r15Facts->EntryDemanded.isZero(),
                     "split callee-saved R15 save pulled EntryDemanded bits");
        const auto *shape = functionShape(summary, functionName);
        ok &= expect(shape != nullptr && shape->ParamWidths.count("R15") == 0,
                     "split callee-saved R15 save created an R15 parameter");
      } else if (requireNonZeroDemanded) {
        ok &= expect(r15Facts->EntryDemanded.getBitWidth() == 64 &&
                         !r15Facts->EntryDemanded.isZero(),
                     "rejected split callee-saved R15 save left "
                     "EntryDemanded zero");
      }
    }
    if (mixedR14High) {
      const auto *r14Facts = registerFacts(*facts, "R14");
      ok &= expect(r14Facts != nullptr &&
                       r14Facts->EntryObserved.getBitWidth() == 64 &&
                       maskEquals(r14Facts->EntryObserved, 64,
                                  0xffffffff00000000ULL),
                   "mixed-register high half was not observed");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after split callee-saved "
                          "prologue case");
}

// 正例 1：逃逸帧上拆分重组（entry@32/entry@0）的已证保留 R15 序言保存，
// 覆盖 FUN_1f8ca0 形态（MayUseEntryMask=0xffffffff 且低 32 位被语义使用）
// 与 MayUseEntryMask=0 两种情形。保存槽无逃逸/无重叠 load，跳过保存后
// EntryDemanded[R15] 必须为 0，高 32 位不得被拉进观察/形参。
bool testEscapedFrameSkipsSplitCalleeSavedPrologueStore() {
  return runEscapedSplitCalleeSavedPrologueCase(
             "demand-escaped-split-r15-lowuse", "escaped_split_r15_lowuse",
             llvm::APInt(64, 0xffffffffULL), llvm::APInt(64, 0),
             /*withLowUse=*/true, /*mixedR14High=*/false,
             /*withOverlappingLoad=*/false, /*withCaller=*/false,
             /*expectSkipped=*/true, /*requireNonZeroDemanded=*/false,
             0xffffffffULL,
             "split R15 prologue save pulled high 32 bits into EntryObserved") &&
         runEscapedSplitCalleeSavedPrologueCase(
             "demand-escaped-split-r15-no-use", "escaped_split_r15_no_use",
             llvm::APInt(64, 0), llvm::APInt(64, 0),
             /*withLowUse=*/false, /*mixedR14High=*/false,
             /*withOverlappingLoad=*/false, /*withCaller=*/false,
             /*expectSkipped=*/true, /*requireNonZeroDemanded=*/false, 0,
             "dead split R15 prologue save was observed");
}

// 负例 1：同形态但 R15 高 32 位 MayBeDefinedMask 非零（未保留）→ 不得跳过，
// EntryDemanded[R15] 必须非零。
bool testEscapedFrameSplitCalleeSavedPrologueStoreKeptWhenHighDefined() {
  return runEscapedSplitCalleeSavedPrologueCase(
      "demand-escaped-split-r15-high-defined",
      "escaped_split_r15_high_defined", llvm::APInt::getAllOnes(64),
      llvm::APInt(64, 0xffffffff00000000ULL), /*withLowUse=*/false,
      /*mixedR14High=*/false, /*withOverlappingLoad=*/false,
      /*withCaller=*/true, /*expectSkipped=*/false,
      /*requireNonZeroDemanded=*/true, ~0ULL,
      "non-preserved high 32 R15 split save was mistakenly skipped");
}

// 负例 2：高位段混入不同寄存器（entry@32(@R14)）→ 必须不被跳过，两个
// 寄存器的入口观察都必须保留。
bool testEscapedFrameSplitCalleeSavedPrologueStoreKeptWhenMixedRegisters() {
  return runEscapedSplitCalleeSavedPrologueCase(
      "demand-escaped-split-r15-mixed-r14", "escaped_split_r15_mixed_r14",
      llvm::APInt(64, 0), llvm::APInt(64, 0), /*withLowUse=*/false,
      /*mixedR14High=*/true, /*withOverlappingLoad=*/false,
      /*withCaller=*/false, /*expectSkipped=*/false,
      /*requireNonZeroDemanded=*/false, 0xffffffffULL,
      "mixed-register split save lost the R15 low half observation");
}

// 负例 3：R15 的高 32 位 RawMayUseEntryMask 非零且保存槽存在重叠 load →
// 严格判据拒绝高位段，重叠 load 又禁止 allowLowByteUsed 重试，必须保留。
bool testEscapedFrameSplitCalleeSavedPrologueStoreKeptWhenRawUseAndLoaded() {
  return runEscapedSplitCalleeSavedPrologueCase(
      "demand-escaped-split-r15-rawuse-load",
      "escaped_split_r15_rawuse_load",
      llvm::APInt(64, 0xffffffff00000000ULL), llvm::APInt(64, 0),
      /*withLowUse=*/false, /*mixedR14High=*/false,
      /*withOverlappingLoad=*/true, /*withCaller=*/true,
      /*expectSkipped=*/false, /*requireNonZeroDemanded=*/true, ~0ULL,
      "raw-use high half with overlapping load was mistakenly skipped");
}

// R15 序言保存/尾声恢复的公共构造：逃逸帧 frame+96 保存 R15.entry，可选
// 低 32 位真实语义读、尾声 load -> notdec.reg.exit(@R15)、把恢复 load 另存
// 全局（真实语义读者），以及 Sound 模式。用于覆盖 FUN_1f8ca0 正例、尾声
// load 另有语义读者的负例与 Sound 模式禁止 allowLowByteUsed 放宽的负例。
bool runEscapedR15PrologueCase(const char *moduleName, const char *functionName,
                               bool sound, bool withLowUse,
                               bool withEpilogueExit,
                               bool epilogueAlsoStoresToGlobal,
                               bool pinnedReturnR15,
                               bool verifyNoHighGapRead,
                               const llvm::APInt &rawMayUseEntry,
                               uint64_t expectedObserved,
                               const char *observedMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  (void)createRegisterGlobal(module, "RSP");
  auto *lowSink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "escaped_r15_prologue_low_sink");
  auto *restoreSink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "escaped_r15_prologue_restore_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
      "escaped_r15_prologue_sink",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryR15 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r15, i64,
      64, 0, nullptr, "R15.entry");
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 128), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, {builder.getInt64(96)}, "frame.saved_r15");
  builder.CreateStore(entryR15, slot);
  if (withLowUse) {
    llvm::Value *low = builder.CreateTrunc(entryR15, i32, "R15.low.trunc");
    builder.CreateStore(low, lowSink);
  }
  // 偏移 0 的 ptrtoint 只让整帧逃逸，不落在保存槽 [96,104) 内。
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  builder.CreateCall(escapeSink, {frameInt});
  if (withEpilogueExit) {
    llvm::Value *loaded = builder.CreateLoad(i64, slot, "R15.restore.load");
    if (epilogueAlsoStoresToGlobal) {
      builder.CreateStore(loaded, restoreSink);
    }
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r15, i64,
        64, 0, loaded, "R15.exit");
  }
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "R15", rawMayUseEntry,
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.Sound = sound;
  if (pinnedReturnR15) {
    notdec::bin2llvm::NativeSignaturePin pin;
    pin.Returns.emplace();
    pin.Returns->push_back(
        notdec::bin2llvm::NativeRegisterSlotSpec{"R15", 64});
    options.PinnedSignatures[functionName] = pin;
  }
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, observedMessage);
  if (facts != nullptr) {
    const auto *r15Facts = registerFacts(*facts, "R15");
    ok &= expect(r15Facts != nullptr, "escaped R15 prologue facts missing");
    ok &= expect(r15Facts != nullptr &&
                     maskEquals(r15Facts->EntryObserved, 64, expectedObserved),
                 observedMessage);
  }
  if (verifyNoHighGapRead) {
    (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
    llvm::Function *rewritten = module.getFunction(functionName);
    ok &= expect(rewritten != nullptr,
                 "rewritten FUN_1f8ca0-like function is missing");
    if (rewritten != nullptr) {
      bool sawHighGapRead = false;
      for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          if (load->getPointerOperand()->stripPointerCasts() == r15) {
            uint64_t loadBits =
                module.getDataLayout()
                    .getTypeStoreSize(load->getType())
                    .getFixedValue() *
                8;
            if (loadBits > 32) {
              sawHighGapRead = true;
            }
          }
          continue;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) {
          continue;
        }
        std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo> partial =
            notdec::bin2llvm::parseNativeRegisterPartialRead(*call);
        if (partial && partial->Global == r15 &&
            partial->BitOffset + partial->ReadWidth > 32) {
          sawHighGapRead = true;
        }
      }
      ok &= expect(!sawHighGapRead,
                   "FUN_1f8ca0-like shape kept an R15 high-half load/gap_read");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after R15 prologue case");
}

// 正例（FUN_1f8ca0 端到端形态）：逃逸帧保存 R15.entry + 尾声恢复 load 仅
// 流向 notdec.reg.exit(@R15)，低 32 位在别处被真实语义读，MayUseEntryMask
// = 0xffffffff。该恢复 load 不是语义读者，序言保存必须跳过：高 32 位不得
// 进入 EntryObserved，Phase 3 也不得生成高位 R15@32 entry.gap_read。
bool testEscapedR15EpilogueRestoreLoadFeedsOnlyExitSkipped() {
  return runEscapedR15PrologueCase(
      "demand-escaped-r15-epilogue-exit", "escaped_r15_epilogue_exit",
      /*sound=*/false, /*withLowUse=*/true, /*withEpilogueExit=*/true,
      /*epilogueAlsoStoresToGlobal=*/false, /*pinnedReturnR15=*/false,
      /*verifyNoHighGapRead=*/true,
      llvm::APInt(64, 0xffffffffULL), 0xffffffffULL,
      "epilogue-only R15 restore load blocked prologue skip and pulled high "
      "32 bits");
}

// 负例（尾声恢复 load 另有真实语义使用）：同一恢复 load 还存入全局内存，
// loadOnlyFeedsPreservedExit 必须拒绝放行，保存不得跳过，EntryObserved 保持
// 全 64 位。
bool testEscapedR15EpilogueRestoreLoadWithSemanticUseKept() {
  return runEscapedR15PrologueCase(
      "demand-escaped-r15-epilogue-semantic",
      "escaped_r15_epilogue_semantic",
      /*sound=*/false, /*withLowUse=*/true, /*withEpilogueExit=*/true,
      /*epilogueAlsoStoresToGlobal=*/true, /*pinnedReturnR15=*/false,
      /*verifyNoHighGapRead=*/false,
      llvm::APInt(64, 0xffffffffULL), ~0ULL,
      "epilogue restore load with a semantic global store was mistakenly "
      "ignored");
}

// 负例（M2）：Options.Sound=true + rawUse!=0 + 保存槽无重叠 load。默认模式
// 会走 allowLowByteUsed 放宽跳过死保存，但 Sound 模式必须与 Phase 3 严格
// 一致：禁止放宽，保存不得跳过，EntryObserved 保持全 64 位。
bool testEscapedR15LowByteRawUseNotSkippedInSoundMode() {
  return runEscapedR15PrologueCase(
      "demand-escaped-r15-sound", "escaped_r15_sound_lowbyte",
      /*sound=*/true, /*withLowUse=*/true, /*withEpilogueExit=*/false,
      /*epilogueAlsoStoresToGlobal=*/false, /*pinnedReturnR15=*/false,
      /*verifyNoHighGapRead=*/false,
      llvm::APInt(64, 0xffffffffULL), ~0ULL,
      "Sound mode allowed allowLowByteUsed prologue skip");
}

// 负例（B1）：FUN_1f8ca0 同形态，但通过 Options.PinnedSignatures[F] 钉死
// 返回 @R15。initializePinnedSignature 会直接给 Exit load 注入 LiveOut；
// 逃逸帧上 observeFrameLoad 不会把需求反向传回保存 store，因此放宽路径必须
// 检测到 pinned 签名并回退到原重叠 load 判据，不得跳过序言保存：EntryObserved
// 必须包含保存的高 32 位，不得静默丢位。
bool testEscapedR15PinnedReturnKeepsEpilogueSaveObserved() {
  return runEscapedR15PrologueCase(
      "demand-escaped-r15-pinned-return", "escaped_r15_pinned_return",
      /*sound=*/false, /*withLowUse=*/true, /*withEpilogueExit=*/true,
      /*epilogueAlsoStoresToGlobal=*/false, /*pinnedReturnR15=*/true,
      /*verifyNoHighGapRead=*/false,
      llvm::APInt(64, 0xffffffffULL), ~0ULL,
      "pinned R15 return let exit-only load hide the saved high 32 bits");
}

enum class UnresolvedFrameLoadKind {
  PhiMergedGep,
  SelectMergedGep,
  DynamicIntToPtr,
};

// 负例（M1）公共构造：FUN_1f8ca0 同形态的逃逸帧序言保存（frame+96 保存
// R15.entry，低 32 位在别处被真实使用，rawUse=0xffffffff 触发放宽路径），
// 但从保存槽读取一个地址无法解析为唯一 (base, offset) 的 load：PHI/Select
// 合并两个同帧 GEP，或 inttoptr(add(ptrtoint(frame), %dynamic))。该 load 的
// 结果存入全局（语义观察），FrameAccessIndexes 必须标记 HasUnresolvedLoad
// 阻止跳过序言保存，EntryObserved[R15] 必须保持全 64 位。
bool runEscapedR15UnresolvedFrameLoadCase(
    const char *moduleName, const char *functionName,
    UnresolvedFrameLoadKind kind, const char *kindName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  (void)createRegisterGlobal(module, "RSP");
  auto *lowSink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unresolved_r15_low_sink");
  auto *loadSink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unresolved_r15_load_sink");
  auto *dynamicOffset = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unresolved_r15_dynamic_offset");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unresolved_r15_condition");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
      "unresolved_r15_escape_sink",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryR15 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r15, i64,
      64, 0, nullptr, "R15.entry");
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 128), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, {builder.getInt64(96)}, "frame.saved_r15");
  builder.CreateStore(entryR15, slot);
  llvm::Value *low = builder.CreateTrunc(entryR15, i32, "R15.low.trunc");
  builder.CreateStore(low, lowSink);
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  builder.CreateCall(escapeSink, {frameInt});
  switch (kind) {
  case UnresolvedFrameLoadKind::PhiMergedGep: {
    llvm::BasicBlock *left =
        llvm::BasicBlock::Create(context, "left", function);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(context, "right", function);
    llvm::BasicBlock *join =
        llvm::BasicBlock::Create(context, "join", function);
    llvm::Value *takeLeft = builder.CreateLoad(i1, condition, "take.left");
    builder.CreateCondBr(takeLeft, left, right);
    llvm::IRBuilder<> leftBuilder(left);
    llvm::Value *leftSlot = leftBuilder.CreateInBoundsGEP(
        i8, frame, {leftBuilder.getInt64(96)}, "frame.saved_r15.left");
    leftBuilder.CreateBr(join);
    llvm::IRBuilder<> rightBuilder(right);
    llvm::Value *rightSlot = rightBuilder.CreateInBoundsGEP(
        i8, frame, {rightBuilder.getInt64(96)}, "frame.saved_r15.right");
    rightBuilder.CreateBr(join);
    llvm::IRBuilder<> joinBuilder(join);
    llvm::PHINode *merged =
        joinBuilder.CreatePHI(ptrType, 2, "frame.saved_r15.phi");
    merged->addIncoming(leftSlot, left);
    merged->addIncoming(rightSlot, right);
    llvm::Value *loaded =
        joinBuilder.CreateLoad(i64, merged, "R15.unresolved.load");
    joinBuilder.CreateStore(loaded, loadSink);
    joinBuilder.CreateRetVoid();
    break;
  }
  case UnresolvedFrameLoadKind::SelectMergedGep: {
    llvm::Value *slotA = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(96)}, "frame.saved_r15.a");
    llvm::Value *slotB = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(96)}, "frame.saved_r15.b");
    llvm::Value *condVal =
        builder.CreateLoad(i1, condition, "unresolved.cond");
    llvm::Value *merged = builder.CreateSelect(
        condVal, slotA, slotB, "frame.saved_r15.select");
    llvm::Value *loaded =
        builder.CreateLoad(i64, merged, "R15.unresolved.load");
    builder.CreateStore(loaded, loadSink);
    builder.CreateRetVoid();
    break;
  }
  case UnresolvedFrameLoadKind::DynamicIntToPtr: {
    llvm::Value *offset =
        builder.CreateLoad(i64, dynamicOffset, "unresolved.dynamic");
    llvm::Value *address =
        builder.CreateAdd(frameInt, offset, "frame.saved.dynamic.add");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, ptrType, "frame.saved.dynamic.ptr");
    llvm::Value *loaded =
        builder.CreateLoad(i64, pointer, "R15.unresolved.load");
    builder.CreateStore(loaded, loadSink);
    builder.CreateRetVoid();
    break;
  }
  }

  overrideRegisterSummaryMasks(*function, "R15",
                               llvm::APInt(64, 0xffffffffULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr,
                   "unresolved frame load function facts missing");
  if (facts != nullptr) {
    const auto *r15Facts = registerFacts(*facts, "R15");
    ok &= expect(r15Facts != nullptr,
                 "unresolved frame load R15 facts missing");
    if (r15Facts != nullptr) {
      bool preservedHigh =
          (r15Facts->EntryObserved & llvm::APInt(64, 0xffffffff00000000ULL)) ==
          llvm::APInt(64, 0xffffffff00000000ULL);
      ok &= expect(preservedHigh && r15Facts->EntryObserved.getBitWidth() == 64,
                   kindName);
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after unresolved frame load");
}

bool testEscapedR15PhiMergedFrameLoadBlocksPrologueSkip() {
  return runEscapedR15UnresolvedFrameLoadCase(
      "demand-escaped-r15-unresolved-phi", "escaped_r15_unresolved_phi",
      UnresolvedFrameLoadKind::PhiMergedGep,
      "PHI-merged frame GEP load did not block R15 prologue skip");
}

bool testEscapedR15SelectMergedFrameLoadBlocksPrologueSkip() {
  return runEscapedR15UnresolvedFrameLoadCase(
      "demand-escaped-r15-unresolved-select", "escaped_r15_unresolved_select",
      UnresolvedFrameLoadKind::SelectMergedGep,
      "select-merged frame GEP load did not block R15 prologue skip");
}

bool testEscapedR15DynamicIntToPtrFrameLoadBlocksPrologueSkip() {
  return runEscapedR15UnresolvedFrameLoadCase(
      "demand-escaped-r15-unresolved-dynamic",
      "escaped_r15_unresolved_dynamic",
      UnresolvedFrameLoadKind::DynamicIntToPtr,
      "dynamic inttoptr frame load did not block R15 prologue skip");
}

enum class EscapedFrameLoadUseKind {
  DeadUnused,
  VolatileUnused,
  IcmpUser,
  ExitlessPureCycle,
};

// m1/m2 公共构造：FUN_1f8ca0 同形态的逃逸帧序言保存（rawUse=0xffffffff
// 触发放宽路径），保存槽上分别放：
//   - 普通 use_empty() 死 load：显式死 load 豁免，允许跳过，EntryObserved
//     只剩低 32 位；
//   - volatile 死 load / ICmp 使用 / 无 Exit 的纯节点死环：均必须视为语义
//     读者阻断跳过，EntryObserved 保持全 64 位。
bool runEscapedR15RestoreLoadUseCase(
    const char *moduleName, const char *functionName,
    EscapedFrameLoadUseKind kind, uint64_t expectedObserved,
    const char *observedMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  (void)createRegisterGlobal(module, "RSP");
  auto *lowSink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "restore_use_r15_low_sink");
  auto *cmpSink = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "restore_use_r15_cmp_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
      "restore_use_r15_escape_sink",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryR15 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r15, i64,
      64, 0, nullptr, "R15.entry");
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 128), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, {builder.getInt64(96)}, "frame.saved_r15");
  builder.CreateStore(entryR15, slot);
  llvm::Value *low = builder.CreateTrunc(entryR15, i32, "R15.low.trunc");
  builder.CreateStore(low, lowSink);
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  builder.CreateCall(escapeSink, {frameInt});
  switch (kind) {
  case EscapedFrameLoadUseKind::DeadUnused: {
    (void)builder.CreateLoad(i64, slot, "R15.dead.load");
    builder.CreateRetVoid();
    break;
  }
  case EscapedFrameLoadUseKind::VolatileUnused: {
    llvm::LoadInst *volatileLoad =
        builder.CreateLoad(i64, slot, "R15.volatile.load");
    volatileLoad->setVolatile(true);
    (void)volatileLoad;
    builder.CreateRetVoid();
    break;
  }
  case EscapedFrameLoadUseKind::IcmpUser: {
    llvm::Value *loaded =
        builder.CreateLoad(i64, slot, "R15.icmp.load");
    llvm::Value *cmp =
        builder.CreateICmpEQ(loaded, builder.getInt64(0), "R15.load.cmp");
    builder.CreateStore(cmp, cmpSink);
    builder.CreateRetVoid();
    break;
  }
  case EscapedFrameLoadUseKind::ExitlessPureCycle: {
    llvm::Value *loaded =
        builder.CreateLoad(i64, slot, "R15.cycle.load");
    llvm::BasicBlock *loop =
        llvm::BasicBlock::Create(context, "loop", function);
    builder.CreateBr(loop);
    llvm::IRBuilder<> loopBuilder(loop);
    llvm::PHINode *phi = loopBuilder.CreatePHI(i64, 2, "R15.cycle.phi");
    llvm::Value *frozen =
        loopBuilder.CreateFreeze(phi, "R15.cycle.freeze");
    phi->addIncoming(loaded, entry);
    phi->addIncoming(frozen, loop);
    loopBuilder.CreateBr(loop);
    break;
  }
  }

  overrideRegisterSummaryMasks(*function, "R15",
                               llvm::APInt(64, 0xffffffffULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr,
                   "restore load use function facts missing");
  if (facts != nullptr) {
    const auto *r15Facts = registerFacts(*facts, "R15");
    ok &= expect(r15Facts != nullptr, "restore load use R15 facts missing");
    if (r15Facts != nullptr) {
      ok &= expect(maskEquals(r15Facts->EntryObserved, 64, expectedObserved),
                   observedMessage);
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after restore load use");
}

bool testEscapedR15DeadRestoreLoadExempted() {
  return runEscapedR15RestoreLoadUseCase(
      "demand-escaped-r15-dead-load", "escaped_r15_dead_load",
      EscapedFrameLoadUseKind::DeadUnused, 0xffffffffULL,
      "use_empty dead R15 frame load was not exempted");
}

bool testEscapedR15VolatileRestoreLoadBlocksPrologueSkip() {
  return runEscapedR15RestoreLoadUseCase(
      "demand-escaped-r15-volatile-load", "escaped_r15_volatile_load",
      EscapedFrameLoadUseKind::VolatileUnused, ~0ULL,
      "volatile R15 frame load was mistakenly exempted");
}

bool testEscapedR15IcmpRestoreLoadUseBlocksPrologueSkip() {
  return runEscapedR15RestoreLoadUseCase(
      "demand-escaped-r15-icmp-load", "escaped_r15_icmp_load",
      EscapedFrameLoadUseKind::IcmpUser, ~0ULL,
      "ICmp use of R15 frame load was mistakenly treated as Exit-only");
}

bool testEscapedR15ExitlessCycleRestoreLoadBlocksPrologueSkip() {
  return runEscapedR15RestoreLoadUseCase(
      "demand-escaped-r15-exitless-cycle", "escaped_r15_exitless_cycle",
      EscapedFrameLoadUseKind::ExitlessPureCycle, ~0ULL,
      "exitless pure-node cycle of R15 frame load was mistakenly exempted");
}

// 负例（M1）：高位叶 entry@32(@R15) 存入逃逸帧槽，RawMayUseEntryMask 仅低
// 字节非零，槽位存在语义重叠 load。lowByteUsed 必须检查低字节与叶整段区间
// 的并集：不得因 BitOffset>0 漏查低字节而把带语义读者的保存误判为死保存。
bool testEscapedHighOffsetLeafLowByteRawUseKeptWhenLoaded() {
  llvm::LLVMContext context;
  llvm::Module module("demand-escaped-high-offset-leaf-rawuse-load", context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  (void)createRegisterGlobal(module, "RSP");
  auto *loadSink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "high_offset_leaf_load_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
      "escaped_high_offset_leaf_sink",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "escaped_high_offset_leaf_rawuse_load", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *highEntry = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r15, i32,
      32, 32, nullptr, "R15.high.entry");
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 32), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, {builder.getInt64(8)}, "frame.saved_r15_high");
  builder.CreateStore(highEntry, slot);
  llvm::Value *loaded = builder.CreateLoad(i32, slot, "R15.high.from_frame");
  builder.CreateStore(loaded, loadSink);
  llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
  builder.CreateCall(escapeSink, {frameInt});
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "R15", llvm::APInt(64, 0x1),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts =
      functionFacts(summary, "escaped_high_offset_leaf_rawuse_load");
  bool ok = expect(facts != nullptr, "high offset leaf facts missing");
  if (facts != nullptr) {
    const auto *r15Facts = registerFacts(*facts, "R15");
    ok &= expect(r15Facts != nullptr, "high offset leaf R15 facts missing");
    ok &= expect(
        r15Facts != nullptr &&
            maskEquals(r15Facts->EntryObserved, 64, 0xffffffff00000000ULL),
        "high offset leaf with low-byte raw use was skipped despite semantic "
        "load");
  }
  return ok &&
         verifyOk(module, "module failed verifier after high offset leaf case");
}

// 根函数的出口值只来自已知 void 外部调用（_ZdlPvm）的 clobber 时，它只是
// deleting destructor，并没有真正的返回值，不能注入 ABI 返回槽的出口活跃性。
// 对照：未知外部调用可能真的返回调用者观察的值，返回常量的根函数也有返回值，
// 两者都必须保留 LiveOut[RAX]。
bool testRootFunctionEndingInKnownVoidDeleteCallSkipsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-known-void-delete", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee deleteSized = module.getOrInsertFunction(
      "_ZdlPvm",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {ptrType, i64}, false));
  llvm::FunctionCallee unknownExternal =
      module.getOrInsertFunction("root_unknown_external", voidType);

  llvm::Function *deleteRoot = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "known_void_delete_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", deleteRoot));
    llvm::Value *pre = builder.CreateLoad(i64, rax, "RAX.pre");
    builder.CreateCall(deleteSized,
                       {llvm::ConstantPointerNull::get(ptrType),
                        llvm::ConstantInt::get(i64, 8)});
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, pre, "RAX.call_out");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *unknownRoot = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "unknown_external_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", unknownRoot));
    llvm::Value *pre = builder.CreateLoad(i64, rax, "RAX.pre");
    builder.CreateCall(unknownExternal);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, pre, "RAX.call_out");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *constantRoot = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "constant_return_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", constantRoot));
    llvm::Value *constant = llvm::ConstantInt::get(i64, 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, constant, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto liveOut = [&](llvm::StringRef name, uint64_t expected,
                     const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "root function facts missing")) {
      return false;
    }
    const auto *raxFacts = registerFacts(*facts, "RAX");
    if (!expect(raxFacts != nullptr, "root RAX facts missing")) {
      return false;
    }
    return expect(maskEquals(raxFacts->LiveOut, 64, expected), message);
  };

  bool ok = true;
  ok &= liveOut("known_void_delete_root", 0,
                "known void delete clobber still got ABI return live-out");
  ok &= liveOut("unknown_external_root", ~0ULL,
                "unknown external call lost its ABI return live-out");
  ok &= liveOut("constant_return_root", ~0ULL,
                "constant-return root lost its ABI return live-out");
  return ok && verifyOk(module, "module failed verifier after void delete root");
}

// 根函数先写 RAX 再尾调内部 void helper：helper 可能改写 RAX（自身递归和
// _ZdlPv clobber），但它的全部低字节出口都只来自 void 外部调用或未写入的
// 入口值。根函数的尾调用不是真正的返回值，两者的 LiveOut[RAX] 都必须为 0。
bool testRootFunctionTailCallingVoidInternalHelperSkipsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-void-helper", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "erase_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee deleteVoid = module.getOrInsertFunction(
      "_ZdlPv",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));

  llvm::Function *eraseTree = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "erase_tree", module);
  llvm::BasicBlock *eraseEntry =
      llvm::BasicBlock::Create(context, "entry", eraseTree);
  llvm::BasicBlock *eraseDealloc =
      llvm::BasicBlock::Create(context, "dealloc", eraseTree);
  llvm::BasicBlock *eraseRecurse =
      llvm::BasicBlock::Create(context, "recurse", eraseTree);
  llvm::BasicBlock *eraseEarly =
      llvm::BasicBlock::Create(context, "early", eraseTree);
  {
    llvm::IRBuilder<> builder(eraseEntry);
    llvm::Value *entryRax = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rax, i64,
        64, 0, nullptr, "RAX.entry");
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    builder.CreateCondBr(take, eraseDealloc, eraseEarly);

    llvm::IRBuilder<> deallocBuilder(eraseDealloc);
    deallocBuilder.CreateCall(deleteVoid,
                              {llvm::ConstantPointerNull::get(ptrType)});
    llvm::Value *deletePost =
        notdec::bin2llvm::createNativeRegisterBoundary(
            deallocBuilder,
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax, i64,
            64, 0, entryRax, "RAX.call_out.delete");
    notdec::bin2llvm::createNativeRegisterBoundary(
        deallocBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit,
        rax, i64, 64, 0, deletePost, "RAX.exit.delete");
    deallocBuilder.CreateBr(eraseRecurse);

    llvm::IRBuilder<> recurseBuilder(eraseRecurse);
    recurseBuilder.CreateCall(eraseTree);
    llvm::Value *recursivePost =
        notdec::bin2llvm::createNativeRegisterBoundary(
            recurseBuilder,
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax, i64,
            64, 0, entryRax, "RAX.call_out.self");
    notdec::bin2llvm::createNativeRegisterBoundary(
        recurseBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit,
        rax, i64, 64, 0, recursivePost, "RAX.exit.self");
    recurseBuilder.CreateBr(eraseEarly);

    llvm::IRBuilder<> earlyBuilder(eraseEarly);
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64, 64, 0, entryRax, "RAX.exit.entry");
    earlyBuilder.CreateRetVoid();
  }

  llvm::Function *rootDtor = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "root_dtor", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", rootDtor));
    storeRegister(builder, rax, llvm::ConstantInt::get(i64, 0x1234), "RAX");
    llvm::Value *pre = builder.CreateLoad(i64, rax, "RAX.pre");
    builder.CreateCall(eraseTree);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, pre, "RAX.call_out");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  // erase_tree 可能改写 RAX（自递归 / _ZdlPv clobber），但原始入口读为零、
  // 早退路径保留入口值。
  overrideRegisterSummaryMasks(*eraseTree, "RAX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto liveOut = [&](llvm::StringRef name, uint64_t expected,
                     const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "void helper function facts missing")) {
      return false;
    }
    const auto *raxFacts = registerFacts(*facts, "RAX");
    if (!expect(raxFacts != nullptr, "void helper RAX facts missing")) {
      return false;
    }
    return expect(maskEquals(raxFacts->LiveOut, 64, expected), message);
  };

  bool ok = true;
  ok &= liveOut("root_dtor", 0,
                "root dtor tail-calling a void helper got ABI return live-out");
  ok &= liveOut("erase_tree", 0,
                "void helper's void/entry exit sources leaked ABI return live-out");
  return ok && verifyOk(module,
                        "module failed verifier after void helper tail call");
}

// 条件分支内的间接调用把返回值写进未逃逸帧槽，合并块再 load：store 不支配
// load，但仍是到达写，必须观察 %RAX.call_out，否则 Phase 3 会把间接调用错误
// 重写成 call void。前置块里被两条分支完全覆盖的死写不能被错误保留。
bool testNonDominatingFrameStoreReachesLoadAndObservesIndirectReturn() {
  llvm::LLVMContext context;
  llvm::Module module("demand-frame-reaching-store", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_branch_condition");
  auto *target = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_indirect_target");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_sink");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionType *indirectType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "branch_frame_indirect_return", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", function);
  llvm::BasicBlock *otherBlock =
      llvm::BasicBlock::Create(context, "other", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
      entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
      i64, 64, 0, nullptr, "RDI.entry");
  llvm::AllocaInst *frame = entryBuilder.CreateAlloca(
      llvm::ArrayType::get(i64, 4), nullptr, "notdec_stack.native");
  entryBuilder.CreateCall(keep, {frame});
  llvm::Value *slot = entryBuilder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {entryBuilder.getInt64(0), entryBuilder.getInt64(0)}, "frame.slot");
  // 死写：两条分支都会完整覆盖该槽，反向到达收集不应越过分支继续保留它。
  entryBuilder.CreateStore(entryRdi, slot);
  llvm::Value *take =
      entryBuilder.CreateLoad(i1, condition, "frame.take");
  entryBuilder.CreateCondBr(take, callBlock, otherBlock);

  llvm::IRBuilder<> callBuilder(callBlock);
  llvm::Value *targetFn =
      callBuilder.CreateLoad(ptrType, target, "indirect.target");
  callBuilder.CreateCall(indirectType, targetFn);
  llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
      callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
      i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out");
  callBuilder.CreateStore(post, slot);
  callBuilder.CreateBr(merge);

  llvm::IRBuilder<> otherBuilder(otherBlock);
  otherBuilder.CreateStore(llvm::ConstantInt::get(i64, 0x1234), slot);
  otherBuilder.CreateBr(merge);

  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::Value *reloaded =
      mergeBuilder.CreateLoad(i64, slot, "frame.reload");
  mergeBuilder.CreateStore(reloaded, sink);
  mergeBuilder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "branch_frame_indirect_return");
  bool ok = expect(facts != nullptr, "frame reaching facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    const auto *rdiFacts = registerFacts(*facts, "RDI");
    ok &= expect(raxFacts != nullptr, "frame reaching RAX facts missing");
    ok &= expect(rdiFacts != nullptr, "frame reaching RDI facts missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->ExternalReturn, 64, ~0ULL),
                 "non-dominating frame store lost the indirect call return");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, 0),
                 "fully overwritten dead frame store was still observed");
  }
  return ok &&
         verifyOk(module, "module failed verifier after reaching frame store");
}

// 根函数两条正常出口路径：一条调用已知 void 的 _ZdlPvm 后直接 ret，另一条
// 调用未知外部函数后 ret。只要任意一条路径的低 8 位明确只来自已知 void
// clobber，就不应注入 ABI 返回槽活跃性；真实返回常量 / 未知外部的根函数仍要
// 保留。
bool testRootFunctionWithAnyKnownVoidClobberExitPathSkipsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-any-void-clobber", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "any_void_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee deleteSized = module.getOrInsertFunction(
      "_ZdlPvm",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {ptrType, i64}, false));
  llvm::FunctionCallee unknownExternal =
      module.getOrInsertFunction("root_unknown_external", voidType);

  llvm::Function *anyVoidRoot = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "any_known_void_clobber_root", module);
  llvm::BasicBlock *anyEntry =
      llvm::BasicBlock::Create(context, "entry", anyVoidRoot);
  llvm::BasicBlock *deleteBlock =
      llvm::BasicBlock::Create(context, "delete", anyVoidRoot);
  llvm::BasicBlock *unknownBlock =
      llvm::BasicBlock::Create(context, "unknown", anyVoidRoot);
  {
    llvm::IRBuilder<> builder(anyEntry);
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    builder.CreateCondBr(take, deleteBlock, unknownBlock);

    llvm::IRBuilder<> deleteBuilder(deleteBlock);
    deleteBuilder.CreateCall(deleteSized,
                             {llvm::ConstantPointerNull::get(ptrType),
                              llvm::ConstantInt::get(i64, 8)});
    llvm::Value *deletePost =
        notdec::bin2llvm::createNativeRegisterBoundary(
            deleteBuilder,
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax, i64,
            64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.delete");
    notdec::bin2llvm::createNativeRegisterBoundary(
        deleteBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit,
        rax, i64, 64, 0, deletePost, "RAX.exit.delete");
    deleteBuilder.CreateRetVoid();

    llvm::IRBuilder<> unknownBuilder(unknownBlock);
    unknownBuilder.CreateCall(unknownExternal);
    llvm::Value *unknownPost =
        notdec::bin2llvm::createNativeRegisterBoundary(
            unknownBuilder,
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax, i64,
            64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.unknown");
    notdec::bin2llvm::createNativeRegisterBoundary(
        unknownBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit,
        rax, i64, 64, 0, unknownPost, "RAX.exit.unknown");
    unknownBuilder.CreateRetVoid();
  }

  llvm::Function *constantRoot = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "any_constant_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", constantRoot));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 1), "RAX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *unknownRoot = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "any_unknown_external_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", unknownRoot));
    builder.CreateCall(unknownExternal);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto liveOut = [&](llvm::StringRef name, uint64_t expected,
                     const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "any-void root facts missing")) {
      return false;
    }
    const auto *raxFacts = registerFacts(*facts, "RAX");
    if (!expect(raxFacts != nullptr, "any-void root RAX facts missing")) {
      return false;
    }
    return expect(maskEquals(raxFacts->LiveOut, 64, expected), message);
  };

  bool ok = true;
  ok &= liveOut("any_known_void_clobber_root", 0,
                "a known-void clobber exit path did not suppress ABI return live-out");
  ok &= liveOut("any_constant_root", ~0ULL,
                "constant-return root lost its ABI return live-out");
  ok &= liveOut("any_unknown_external_root", ~0ULL,
                "unknown external root lost its ABI return live-out");
  return ok &&
         verifyOk(module, "module failed verifier after any-void clobber root");
}

// 根 bool 返回只写了低 8 位，入口 [8:32) 的未初始化垃圾可能到达出口：
// 结构效应事实给出 RawMayUseEntry=0、MayBeEntry 低字节=0、bits 8..31 非 0，
// ABI 返回槽活跃性应收窄到低 8 位。
bool testRootBoolReturnWithUnwrittenUpperRaxBitsNarrowsToI8() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-bool-unwritten-upper", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "bool_unwritten_upper_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 1), "RAX.exit");
    builder.CreateRetVoid();
  }
  // setcc 类 bool 返回：入口低字节不可能到达出口，但 bit 8..31 是未写入口垃圾。
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "bool_unwritten_upper_root");
  bool ok = expect(facts != nullptr, "bool upper root facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "bool upper root RAX facts missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->LiveOut, 64, 0xff),
                 "unwritten upper RAX garbage was not narrowed to i8");
  }
  return ok && verifyOk(module,
                        "module failed verifier after bool upper narrowing");
}

// 根 bool 返回：低 8 位来自真实 bool 计算，出口 [8:32) 经 phi/trunc/lshr
// 来自已证保留的 RBX 入口高位。RBX 是 ABI Unaffected 且本函数从未定义它，
// 因此高位是垃圾，LiveOut[RAX] 收窄为低 8 位，且不能反向拉出 RBX 形参。
bool testRootBoolReturnWithPreservedCalleeSavedUpperBitsNarrowsToI8() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-bool-callee-saved-upper", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)createRegisterGlobal(module, "RSP");
  auto *boolSource = new llvm::GlobalVariable(
      module, i8, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "preserved_upper_bool_source");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "preserved_upper_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "bool_preserved_upper_root", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *highValue =
      llvm::BasicBlock::Create(context, "high", root);
  llvm::BasicBlock *zeroValue =
      llvm::BasicBlock::Create(context, "zero", root);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", root);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *low = entryBuilder.CreateLoad(i8, boolSource, "bool.low");
  llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
      entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
      i64, 64, 0, nullptr, "RBX.entry");
  llvm::Value *shifted = entryBuilder.CreateLShr(
      entryRbx, llvm::ConstantInt::get(i64, 8), "rbx.high");
  llvm::Value *truncated =
      entryBuilder.CreateTrunc(shifted, i24, "rbx.high.trunc");
  llvm::Value *take =
      entryBuilder.CreateLoad(i1, condition, "preserved.take");
  entryBuilder.CreateCondBr(take, highValue, zeroValue);
  llvm::IRBuilder<> highBuilder(highValue);
  highBuilder.CreateBr(merge);
  llvm::IRBuilder<> zeroBuilder(zeroValue);
  zeroBuilder.CreateBr(merge);

  llvm::IRBuilder<> mergeBuilder(merge);
  llvm::PHINode *upperPhi = mergeBuilder.CreatePHI(i24, 2, "upper.phi");
  upperPhi->addIncoming(truncated, highValue);
  upperPhi->addIncoming(llvm::ConstantInt::get(i24, 0), zeroValue);
  notdec::bin2llvm::createNativeRegisterBoundary(
      mergeBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
      i8, 8, 0, low, "RAX.exit.low");
  notdec::bin2llvm::createNativeRegisterBoundary(
      mergeBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
      i24, 24, 8, upperPhi, "RAX.exit.upper");
  mergeBuilder.CreateRetVoid();

  // RBX 只作为 callee-saved 保存/恢复，从未被本函数定义；MayUseEntry 全开，
  // 确保一旦高位垃圾进入返回槽就会实际拉出 RBX 形参。
  overrideRegisterSummaryMasks(*root, "RBX", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "bool_preserved_upper_root");
  bool ok = expect(facts != nullptr, "bool preserved upper facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    const auto *rbxFacts = registerFacts(*facts, "RBX");
    ok &= expect(raxFacts != nullptr, "bool preserved upper RAX facts missing");
    ok &= expect(rbxFacts != nullptr, "bool preserved upper RBX facts missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->LiveOut, 64, 0xff),
                 "preserved callee-saved upper RAX bits were not narrowed to i8");
    ok &= expect(rbxFacts != nullptr &&
                     maskEquals(rbxFacts->EntryDemanded, 64, 0),
                 "preserved callee-saved upper garbage pulled an RBX entry param");
  }
  return ok &&
         verifyOk(module, "module failed verifier after callee-saved narrowing");
}

// 同一基本块内 load 之后还有循环携带 store：首轮 load 看不到块尾 store，但
// 回边回到同一块后该 store 必然到达下一轮 load。反向到达收集不能因为
// initialBlock 已进 visitedBlocks 就跳过对块尾的第二次完整扫描。
bool testLoopCarriedFrameStoreAfterLoadReachesNextIteration() {
  llvm::LLVMContext context;
  llvm::Module module("demand-frame-loop-carried-store", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "loop_frame_condition");
  auto *target = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "loop_frame_indirect_target");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "loop_frame_sink");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {ptrType}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionType *indirectType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "loop_carried_frame_store", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::AllocaInst *frame = entryBuilder.CreateAlloca(
      llvm::ArrayType::get(i64, 4), nullptr, "notdec_stack.native");
  entryBuilder.CreateCall(keep, {frame});
  llvm::Value *slot = entryBuilder.CreateInBoundsGEP(
      frame->getAllocatedType(), frame,
      {entryBuilder.getInt64(0), entryBuilder.getInt64(0)}, "frame.slot");
  entryBuilder.CreateStore(llvm::ConstantInt::get(i64, 0), slot);
  llvm::Value *take =
      entryBuilder.CreateLoad(i1, condition, "frame.take");
  entryBuilder.CreateCondBr(take, loop, exit);

  llvm::IRBuilder<> loopBuilder(loop);
  llvm::Value *loaded = loopBuilder.CreateLoad(i64, slot, "frame.load");
  loopBuilder.CreateStore(loaded, sink);
  llvm::Value *targetFn =
      loopBuilder.CreateLoad(ptrType, target, "loop.indirect.target");
  loopBuilder.CreateCall(indirectType, targetFn);
  llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
      loopBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
      i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out");
  // 这条 store 位于 load 之后，但经 loop -> loop 回边到达下一轮 load。
  loopBuilder.CreateStore(post, slot);
  loopBuilder.CreateBr(loop);

  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "loop_carried_frame_store");
  bool ok = expect(facts != nullptr, "loop-carried frame facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr,
                 "loop-carried frame RAX facts missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->ExternalReturn, 64, ~0ULL),
                 "loop-carried store after load was not observed through the backedge");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after loop-carried frame store");
}

// 根函数的返回寄存器是 RAX。exit(@RBX) 只是非返回寄存器的边界节点，判据 B
// 必须按目标 global 过滤，不能拿它的高位来源把 LiveOut[RAX] 误收窄为 i8。
// 第一个函数覆盖整宽 exit(@RBX, 0, %RBX.entry)；第二个函数让 RBX 边界的低
// 字节被掩掉、只有 [8:32) 仍来自已证保留的 RBX 入口，确保缺失过滤时确实会
// 误触发收窄。
bool testRootNormalReturnIgnoresNonReturnRegisterExit() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-non-return-exit", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  auto buildRoot = [&](llvm::StringRef name, bool maskLowByte) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64, 64, 0, nullptr, "RBX.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 0x1122334455667788ULL),
        "RAX.exit");
    llvm::Value *rbxValue = entryRbx;
    if (maskLowByte) {
      rbxValue = builder.CreateAnd(
          entryRbx, llvm::ConstantInt::get(i64, 0xffffffffffffff00ULL),
          "rbx.upper");
    }
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rbx, i64,
        64, 0, rbxValue, "RBX.exit");
    builder.CreateRetVoid();
    // 正常 64 位返回值：入口 RAX 不可能到达出口，也没有高位垃圾。
    overrideRegisterSummaryMasks(*function, "RAX", llvm::APInt(64, 0),
                                 llvm::APInt(64, 0),
                                 llvm::APInt::getAllOnes(64));
    // RBX 只作为 callee-saved 入口出现，从未被本函数定义。
    overrideRegisterSummaryMasks(*function, "RBX", llvm::APInt::getAllOnes(64),
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt(64, 0));
    return function;
  };

  buildRoot("root_with_rbx_entry_exit", /*maskLowByte=*/false);
  buildRoot("root_with_rbx_upper_exit", /*maskLowByte=*/true);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto liveOut = [&](llvm::StringRef name, const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "non-return exit root facts missing")) {
      return false;
    }
    const auto *raxFacts = registerFacts(*facts, "RAX");
    if (!expect(raxFacts != nullptr,
                "non-return exit root RAX facts missing")) {
      return false;
    }
    return expect(maskEquals(raxFacts->LiveOut, 64, ~0ULL), message);
  };

  bool ok = true;
  ok &= liveOut("root_with_rbx_entry_exit",
                "exit(@RBX) narrowed a normal 64-bit RAX return to i8");
  ok &= liveOut("root_with_rbx_upper_exit",
                "non-return register upper bits narrowed LiveOut[RAX] to i8");
  return ok && verifyOk(module,
                        "module failed verifier after non-return exit root");
}

// 根函数先写 RAX，再调用一个保留 RAX（MayBeDefined[RAX] 低字节为 0）的内部
// void helper 后返回。保留寄存器的 call_out 是透传，不是 known-void clobber；
// 必须回到调用前的值判断，不能把根函数误判为 void 而丢掉 LiveOut[RAX]。
bool testRootKnownVoidClobberPathRespectsPreservingHelper() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-preserving-helper", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "preserves_rax_helper",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", helper));
    builder.CreateRetVoid();
  }

  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_calls_preserving_helper", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    storeRegister(builder, rax, llvm::ConstantInt::get(i64, 1), "RAX");
    llvm::Value *pre = loadRegister(builder, rax, "RAX", "RAX.pre");
    builder.CreateCall(helper);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, pre, "RAX.call_out");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }
  // helper 明确保留 RAX：任何位都不定义。
  overrideRegisterSummaryMasks(*helper, "RAX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  // root 的 RAX 已被真实写入 1，入口值不可能到达出口。
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "root_calls_preserving_helper");
  bool ok = expect(facts != nullptr, "preserving helper root facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr,
                 "preserving helper root RAX facts missing");
    ok &= expect(
        raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, ~0ULL),
        "preserving internal callee was misread as a known-void RAX clobber");
  }
  return ok && verifyOk(module,
                        "module failed verifier after preserving helper root");
}

// 用户 signature pin 必须直接决定 Phase 2 的 LiveOut / EntryDemanded：
// Returns 非空时只注入用户钉死的位（i8 而不是 ABI i64）；Returns 为空时
// 精确表示 void，完全跳过 ABI 返回槽注入。Params 不受 MayUseEntry 裁剪。
bool testPinnedSignatureInjectsExactLiveOutAndEntryDemand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-pinned-signature", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "pin_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto makeRoot = [&](llvm::StringRef name,
                      uint64_t returnConstant) -> llvm::Function * {
    llvm::Function *root = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", root);
    llvm::IRBuilder<> builder(entry);
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "pinned.arg"), sink);
    storeRegister(builder, rax,
                  llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                         returnConstant),
                  "RAX");
    builder.CreateRetVoid();
    return root;
  };
  makeRoot("pinned_i8_root", 1);
  makeRoot("pinned_void_root", 7);

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  notdec::bin2llvm::NativeSignaturePin i8Pin;
  i8Pin.Params.emplace();
  i8Pin.Params->push_back(notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  i8Pin.Returns.emplace();
  i8Pin.Returns->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RAX", 8});
  notdec::bin2llvm::NativeSignaturePin voidPin;
  voidPin.Params.emplace();
  voidPin.Params->push_back(notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});
  voidPin.Returns.emplace();

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.PinnedSignatures["pinned_i8_root"] = i8Pin;
  options.PinnedSignatures["pinned_void_root"] = voidPin;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.IrUnchanged,
                   "pinned signature demand analysis modified the module");
  const auto *i8Facts = functionFacts(summary, "pinned_i8_root");
  ok &= expect(i8Facts != nullptr, "pinned i8 root facts missing");
  if (i8Facts != nullptr) {
    const auto *raxFacts = registerFacts(*i8Facts, "RAX");
    ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, 0xff),
                 "pinned i8 return did not narrow LiveOut to low 8 bits");
    const auto *rdiFacts = registerFacts(*i8Facts, "RDI");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "pinned RDI parameter was not injected into EntryDemanded");
  }
  const auto *voidFacts = functionFacts(summary, "pinned_void_root");
  ok &= expect(voidFacts != nullptr, "pinned void root facts missing");
  if (voidFacts != nullptr) {
    const auto *raxFacts = registerFacts(*voidFacts, "RAX");
    ok &= expect(raxFacts == nullptr || maskEquals(raxFacts->LiveOut, 64, 0),
                 "pinned empty Returns did not suppress ABI return LiveOut");
    const auto *rdiFacts = registerFacts(*voidFacts, "RDI");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "pinned void root RDI parameter was not injected");
  }
  return ok && verifyOk(module,
                        "module failed verifier after pinned signature demand");
}

// 部分覆盖：仅钉死 Returns 时保留自动推断形参；仅钉死 Params 时保留自动
// ABI 返回值（initializeObservations 仍须调用 initializeAbiReturnLive）。
bool testPartialPinnedSignaturesPreserveInferredSide() {
  llvm::LLVMContext context;
  llvm::Module module("demand-partial-pinned-signatures", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "partial_pin_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  auto makeRoot = [&](llvm::StringRef name,
                      uint64_t returnConstant) -> llvm::Function * {
    llvm::Function *root = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", root);
    llvm::IRBuilder<> builder(entry);
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "partial.arg"),
                        sink);
    storeRegister(
        builder, rax,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                               returnConstant),
        "RAX");
    builder.CreateRetVoid();
    return root;
  };
  makeRoot("partial_returns_root", 1);
  makeRoot("partial_params_root", 2);

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  notdec::bin2llvm::NativeSignaturePin returnsOnly;
  returnsOnly.Returns.emplace();
  notdec::bin2llvm::NativeSignaturePin paramsOnly;
  paramsOnly.Params.emplace();
  paramsOnly.Params->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RDI", 64});

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.PinnedSignatures["partial_returns_root"] = returnsOnly;
  options.PinnedSignatures["partial_params_root"] = paramsOnly;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.IrUnchanged,
                   "partial pinned demand analysis modified the module");
  const auto *returnsFacts = functionFacts(summary, "partial_returns_root");
  ok &= expect(returnsFacts != nullptr,
               "partial returns-only root facts missing");
  if (returnsFacts != nullptr) {
    const auto *raxFacts = registerFacts(*returnsFacts, "RAX");
    ok &= expect(raxFacts == nullptr || maskEquals(raxFacts->LiveOut, 64, 0),
                 "returns-only empty pin did not suppress ABI return LiveOut");
    const auto *rdiFacts = registerFacts(*returnsFacts, "RDI");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "returns-only pin did not keep auto-inferred RDI parameter");
  }
  const auto *paramsFacts = functionFacts(summary, "partial_params_root");
  ok &= expect(paramsFacts != nullptr,
               "partial params-only root facts missing");
  if (paramsFacts != nullptr) {
    const auto *raxFacts = registerFacts(*paramsFacts, "RAX");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->LiveOut, 64, ~0ULL),
                 "params-only pin suppressed the auto-inferred ABI return");
    const auto *rdiFacts = registerFacts(*paramsFacts, "RDI");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "params-only pin did not inject pinned RDI parameter");
  }
  const notdec::bin2llvm::NativeRegisterDemandShapeFacts *returnsShape =
      functionShape(summary, "partial_returns_root");
  ok &= expect(returnsShape != nullptr &&
                   returnsShape->ParamWidths.count("RDI") != 0 &&
                   returnsShape->ReturnWidths.count("RAX") == 0,
               "returns-only root demand shape lost inferred RDI param or "
               "kept void return");
  const notdec::bin2llvm::NativeRegisterDemandShapeFacts *paramsShape =
      functionShape(summary, "partial_params_root");
  ok &= expect(paramsShape != nullptr &&
                   paramsShape->ParamWidths.count("RDI") != 0 &&
                   paramsShape->ReturnWidths.count("RAX") != 0,
               "params-only root demand shape lost auto ABI return");
  return ok && verifyOk(module,
                        "module failed verifier after partial pinned demand");
}

// 调用者读取仅钉死 returns: [] 的 void callee 的 RAX：不得向 callee 反灌
// LiveOut[RAX]，也不能让 callee 长出 RAX 返回槽/形参；观察位落 caller
// BoundaryRead。
bool testPinnedVoidCalleeBlocksCallerLiveOutLeak() {
  llvm::LLVMContext context;
  llvm::Module module("demand-pinned-void-callee-leak", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "pinned_void_callee_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pinned_void_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "callee.arg"),
                        sink);
    storeRegister(builder, rax, llvm::ConstantInt::get(i64, 7), "RAX");
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pinned_void_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 5), "RDI");
    builder.CreateCall(callee);
    llvm::Value *returned =
        loadRegister(builder, rax, "RAX", "returned");
    builder.CreateStore(returned, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeSignaturePin pin;
  pin.Returns.emplace();
  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.PinnedSignatures["pinned_void_callee"] = pin;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  const auto *calleeFacts = functionFacts(summary, "pinned_void_callee");
  const auto *callerFacts = functionFacts(summary, "pinned_void_caller");
  ok &= expect(calleeFacts != nullptr && callerFacts != nullptr,
               "pinned void callee/caller facts missing");
  if (calleeFacts != nullptr) {
    const auto *raxFacts = registerFacts(*calleeFacts, "RAX");
    ok &= expect(raxFacts == nullptr || maskEquals(raxFacts->LiveOut, 64, 0),
                 "pinned void callee received caller LiveOut[RAX]");
    const auto *rdiFacts = registerFacts(*calleeFacts, "RDI");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "pinned void callee lost its auto-inferred RDI parameter");
  }
  if (callerFacts != nullptr) {
    const auto *raxFacts = registerFacts(*callerFacts, "RAX");
    ok &= expect(raxFacts != nullptr &&
                     !raxFacts->BoundaryRead.isZero(),
                 "blocked void callee return did not land caller BoundaryRead");
  }
  const notdec::bin2llvm::NativeRegisterDemandShapeFacts *calleeShape =
      functionShape(summary, "pinned_void_callee");
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ParamWidths.count("RAX") == 0 &&
                   calleeShape->ReturnWidths.count("RAX") == 0 &&
                   calleeShape->ParamWidths.count("RDI") != 0,
               "pinned void callee shape gained RAX or lost RDI");
  return ok && verifyOk(module,
                        "module failed verifier after pinned void callee leak");
}

// Sound 模式下已钉死 Returns 的函数不得再走 initializeCarrierFirst：
// 未声明的写寄存器（RDX）不得被注入 LiveOut，也不得经 ReturnEntry 反灌
// 自动形参；钉死 Returns 非空时 LiveOut 严格等于钉死返回位。
bool testSoundPinnedReturnsSkipCarrierFirst() {
  llvm::LLVMContext context;
  llvm::Module module("demand-sound-pinned-no-carrier", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto makeRoot = [&](llvm::StringRef name) -> llvm::Function * {
    llvm::Function *root = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx, i64,
        64, 0, nullptr, "RDX.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx, i64,
        64, 0, entryRdx, "RDX.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "RAX.exit");
    builder.CreateRetVoid();
    return root;
  };
  llvm::Function *voidRoot = makeRoot("sound_pinned_void_root");
  llvm::Function *raxRoot = makeRoot("sound_pinned_rax_root");
  for (llvm::Function *root : {voidRoot, raxRoot}) {
    // RAX 只作为本地定义的返回槽；RDX 同时具备入口透传与本地定义，若
    // carrier-first 注入 LiveOut(RDX)，addLiveOut 会经 ReturnEntry 反向
    // 生成 RDX 入口形参。
    overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                                 llvm::APInt(64, 0),
                                 llvm::APInt::getAllOnes(64));
    overrideRegisterSummaryMasks(
        *root, "RDX", llvm::APInt::getAllOnes(64),
        llvm::APInt::getAllOnes(64), llvm::APInt::getAllOnes(64));
  }

  notdec::bin2llvm::NativeSignaturePin voidPin;
  voidPin.Returns.emplace();
  notdec::bin2llvm::NativeSignaturePin raxPin;
  raxPin.Returns.emplace();
  raxPin.Returns->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RAX", 8});
  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.Sound = true;
  options.PinnedSignatures["sound_pinned_void_root"] = voidPin;
  options.PinnedSignatures["sound_pinned_rax_root"] = raxPin;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.IrUnchanged,
                   "sound pinned demand analysis modified the module");
  const auto *voidFacts = functionFacts(summary, "sound_pinned_void_root");
  const auto *raxFacts = functionFacts(summary, "sound_pinned_rax_root");
  ok &= expect(voidFacts != nullptr && raxFacts != nullptr,
               "sound pinned root facts missing");
  if (voidFacts != nullptr) {
    const auto *raxLive = registerFacts(*voidFacts, "RAX");
    const auto *rdxLive = registerFacts(*voidFacts, "RDX");
    ok &= expect(raxLive == nullptr || raxLive->LiveOut.isZero(),
                 "returns: [] root received carrier-first LiveOut(RAX)");
    ok &= expect(rdxLive != nullptr && rdxLive->LiveOut.isZero(),
                 "returns: [] root received carrier-first LiveOut(RDX)");
    ok &= expect(rdxLive != nullptr && rdxLive->EntryDemanded.isZero(),
                 "carrier-first LiveOut(RDX) leaked back into EntryDemanded "
                 "through ReturnEntry");
  }
  if (raxFacts != nullptr) {
    const auto *raxLive = registerFacts(*raxFacts, "RAX");
    const auto *rdxLive = registerFacts(*raxFacts, "RDX");
    ok &= expect(raxLive != nullptr &&
                     maskEquals(raxLive->LiveOut, 64, 0xff),
                 "returns: [RAX:8] root LiveOut did not stay at pinned 0xff");
    ok &= expect(rdxLive != nullptr && rdxLive->LiveOut.isZero(),
                 "returns: [RAX] root received carrier-first LiveOut(RDX)");
    ok &= expect(rdxLive != nullptr && rdxLive->EntryDemanded.isZero(),
                 "returns: [RAX] root got RDX EntryDemanded via ReturnEntry");
  }
  return ok && verifyOk(module,
                        "module failed verifier after sound pinned demand");
}

// 钉死 returns: ["RAX"] 的 internal callee：caller 仅 Soft 观察 RAX 时
// processCallOut 必须按 incomingHard=false 传递，不得把 Soft 观察洗白成
// Hard 并经 callee exit(@RAX) 触发嵌套 Tier2 callee 的 R9 返回槽准入；
// Hard 观察路径保持原语义。未钉死的 RDX 观察必须落 caller BoundaryRead。
bool runPinnedReturnsSoftObservationCase(llvm::StringRef moduleName,
                                         bool hardObservation) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName.str(), context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "pinned_soft_callout_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *inner = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pinned_soft_inner",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", inner));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "R9.exit.inner");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*inner, "R9", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pinned_soft_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::CallInst *innerCall = builder.CreateCall(inner);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*innerCall, 1);
    llvm::Value *innerR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r9, i64,
        64, 0, llvm::ConstantInt::get(i64, 0), "R9.call_out.inner", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, innerR9, "RAX.exit.callee");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx, i64,
        64, 0, llvm::ConstantInt::get(i64, 3), "RDX.exit.callee");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));
  overrideRegisterSummaryMasks(*callee, "RDX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pinned_soft_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 2);
    llvm::Value *calleeRax = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.callee", 2);
    llvm::Value *calleeRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RDX.call_out.callee", 2);
    if (hardObservation) {
      builder.CreateStore(calleeRax, sink);
    } else {
      llvm::CallInst *indirect = builder.CreateCall(
          voidType, llvm::ConstantPointerNull::get(builder.getPtrTy()));
      notdec::bin2llvm::setNativeRegisterCallsiteId(*indirect, 3);
      llvm::IRBuilder<> callInBuilder(indirect);
      notdec::bin2llvm::createNativeRegisterBoundary(
          callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
          rax, i64, 64, 0, calleeRax, "RAX.call_in.indirect", 3);
    }
    builder.CreateStore(calleeRdx, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeSignaturePin calleePin;
  calleePin.Returns.emplace();
  calleePin.Returns->push_back(
      notdec::bin2llvm::NativeRegisterSlotSpec{"RAX", 64});
  notdec::bin2llvm::NativeSignaturePin callerPin;
  callerPin.Returns.emplace();
  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.PinnedSignatures["pinned_soft_callee"] = calleePin;
  options.PinnedSignatures["pinned_soft_caller"] = callerPin;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *innerFacts = functionFacts(summary, "pinned_soft_inner");
  const auto *calleeFacts = functionFacts(summary, "pinned_soft_callee");
  const auto *callerFacts = functionFacts(summary, "pinned_soft_caller");
  bool ok = expect(innerFacts != nullptr && calleeFacts != nullptr &&
                       callerFacts != nullptr,
                   "pinned soft call-out facts missing");
  const auto *innerR9 =
      innerFacts != nullptr ? registerFacts(*innerFacts, "R9") : nullptr;
  const auto *calleeRax =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "RAX") : nullptr;
  const auto *calleeR9 =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "R9") : nullptr;
  const auto *calleeRdx =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "RDX") : nullptr;
  const auto *callerRdx =
      callerFacts != nullptr ? registerFacts(*callerFacts, "RDX") : nullptr;
  ok &= expect(calleeRax != nullptr &&
                   maskEquals(calleeRax->LiveOut, 64, ~0ULL),
               "pinned RAX call_out was not accepted into callee LiveOut");
  // 钉死 Returns 在 Phase 2 初始化时已把 callee 的返回槽按 Hard 注入
  // LiveOut，因此无论 caller 这次观察是 Hard 还是 Soft，经 callee
  // exit(@RAX) 到达嵌套 Tier2 callee 的 R9 准入语义都保持不变；该断言既
  // 保护 M1 拆分后的 Hard 路径，也确认 Soft 观察不会额外改变嵌套准入或
  // HardLiveOut 语义。未钉死的 RDX 在两种观察下都必须被拦成 BoundaryRead。
  ok &= expect(innerR9 != nullptr &&
                   maskEquals(innerR9->LiveOut, 64, ~0ULL),
               hardObservation
                   ? "hard pinned RAX observation lost nested Tier2 R9 "
                     "LiveOut"
                   : "soft pinned RAX observation changed nested Tier2 R9 "
                     "admission semantics");
  ok &= expect(calleeR9 == nullptr || calleeR9->BoundaryRead.isZero(),
               "pinned RAX return path left a nested R9 boundary read");
  ok &= expect(calleeRdx != nullptr && calleeRdx->LiveOut.isZero(),
               "unpinned RDX observation entered callee LiveOut");
  ok &= expect(callerRdx != nullptr &&
                   maskEquals(callerRdx->BoundaryRead, 64, ~0ULL),
               "unpinned RDX observation did not become caller BoundaryRead");
  return ok && verifyOk(module,
                        "module failed verifier after pinned soft call-out");
}

bool testPinnedReturnsSoftObservationDoesNotLaunderHard() {
  bool ok = runPinnedReturnsSoftObservationCase(
      "demand-pinned-soft-callout", /*hardObservation=*/false);
  ok &= runPinnedReturnsSoftObservationCase(
      "demand-pinned-hard-callout", /*hardObservation=*/true);
  return ok;
}

// 循环 PHI 互引后经 or 馈入 exit(@RAX)：valueLowByteDefinitelyZero 在
// PHI / select / or 递归里必须共享同一个 visited（回边返回 false）并受深度
// 上限约束。旧实现每个递归分支都新建空集合，%p1 -> %p2 -> %p1 永远命不中
// visited，直接无限递归栈溢出。这里要求分析能正常收敛；环路本身不能证明
// 低字节恒为零，所以 ABI 返回槽 LiveOut 保持完整。
bool testLoopPhiThroughOrExitDoesNotRecurseForever() {
  llvm::LLVMContext context;
  llvm::Module module("demand-loop-phi-or-exit", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "loop_phi_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "loop_phi_or_exit_root",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", root);
  llvm::BasicBlock *done = llvm::BasicBlock::Create(context, "done", root);
  {
    llvm::IRBuilder<> builder(entry);
    builder.CreateBr(loop);

    llvm::IRBuilder<> loopBuilder(loop);
    llvm::PHINode *p1 = loopBuilder.CreatePHI(i64, 2, "p1");
    llvm::PHINode *p2 = loopBuilder.CreatePHI(i64, 2, "p2");
    p1->addIncoming(p2, loop);
    p1->addIncoming(llvm::ConstantInt::get(i64, 1), entry);
    p2->addIncoming(p1, loop);
    p2->addIncoming(llvm::ConstantInt::get(i64, 2), entry);
    llvm::Value *combined = loopBuilder.CreateOr(p1, p2, "p1.or.p2");
    notdec::bin2llvm::createNativeRegisterBoundary(
        loopBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64, 64, 0, combined, "RAX.exit");
    llvm::Value *take = loopBuilder.CreateLoad(i1, loopCondition, "take");
    loopBuilder.CreateCondBr(take, loop, done);

    llvm::IRBuilder<> doneBuilder(done);
    doneBuilder.CreateRetVoid();
  }
  // 进入 initializeAbiReturnLive 的“根函数可能有返回值”判定路径：
  // RAX 曾被定义，且入口读为零。
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "loop_phi_or_exit_root");
  bool ok = expect(facts != nullptr, "loop phi root facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "loop phi root RAX facts missing");
    ok &= expect(
        raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, ~0ULL),
        "cyclic PHI through or was misproven low-byte-zero and lost LiveOut");
  }
  return ok &&
         verifyOk(module, "module failed verifier after loop phi or exit root");
}

// 默认模式的中段入口掩码不能反向传播到 caller：callee 只读 RBX[8:32)
// （bit 0 从未被读）时，即使带一个逃逸帧上的 RBX.entry 保存，也只在 callee
// 自己记录中段被观察位，不能给 caller 的 call_in(@RBX) 注入需求，更不能
// 经调用点把 caller 的返回槽高位拉活。
bool testMidGapEntryDemandDoesNotPropagateToCaller() {
  llvm::LLVMContext context;
  llvm::Module module("demand-midgap-no-reverse", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "midgap_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "midgap_escape_sink", module);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "midgap_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entryRBX = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx, i64,
        64, 0, nullptr, "RBX.entry");
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8, 64), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *slot =
        builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(0)},
                                  "frame.saved_rbx");
    builder.CreateStore(entryRBX, slot);
    llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
    llvm::Value *escaped =
        builder.CreateAdd(frameInt, builder.getInt64(32), "frame.int.escape");
    builder.CreateCall(escapeSink, {escaped});
    llvm::Value *shifted =
        builder.CreateLShr(entryRBX, llvm::ConstantInt::get(i64, 8),
                           "rbx.mid");
    llvm::Value *truncated =
        builder.CreateTrunc(shifted, i24, "rbx.mid.trunc");
    llvm::Value *widened = builder.CreateZExt(truncated, i64, "rbx.mid.ext");
    builder.CreateStore(widened, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "midgap_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRBX = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx, i64,
        64, 0, nullptr, "RBX.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rbx, i64,
        64, 0, entryRBX, "RBX.call_in", /*callsiteId=*/1);
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  // callee 的结构效应：只在中段读 RBX，低字节从未作为入口使用；RBX 是
  // ABI Unaffected 且从未被本函数定义。
  overrideRegisterSummaryMasks(*callee, "RBX", llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  // caller 的原始入口读足够宽：如果仍反向传播，EntryDemanded 会立即变成
  // 0xffffff00。
  overrideRegisterSummaryMasks(*caller, "RBX",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *calleeFacts = functionFacts(summary, "midgap_callee");
  const auto *callerFacts = functionFacts(summary, "midgap_caller");
  bool ok = true;
  ok &= expect(calleeFacts != nullptr, "midgap callee facts missing");
  ok &= expect(callerFacts != nullptr, "midgap caller facts missing");
  if (calleeFacts != nullptr) {
    const auto *rbxFacts = registerFacts(*calleeFacts, "RBX");
    ok &= expect(rbxFacts != nullptr, "midgap callee RBX facts missing");
    // 调用者是无内部调用者的根函数：其 call_in 依赖自身入口，按回调
    // 根护栏整链不可闭合，callee 的中段位也不再记入 EntryDemanded
    // （EntryObserved 的记录不受影响）；caller 侧断言不变。
    ok &= expect(rbxFacts != nullptr &&
                     maskEquals(rbxFacts->EntryDemanded, 64, 0),
                 "callee mid-gap RBX read was promoted toward a root caller");
  }
  if (callerFacts != nullptr) {
    const auto *rbxFacts = registerFacts(*callerFacts, "RBX");
    ok &= expect(rbxFacts != nullptr, "midgap caller RBX facts missing");
    ok &= expect(rbxFacts != nullptr &&
                     maskEquals(rbxFacts->EntryDemanded, 64, 0),
                 "mid-gap start entry mask was propagated back to the caller");
    ok &= expect(rbxFacts != nullptr &&
                     maskEquals(rbxFacts->EntryObserved, 64, 0),
                 "mid-gap start entry mask observed the caller call_in");
  }
  return ok && verifyOk(module,
                        "module failed verifier after mid-gap reverse demand");
}

// 正例：callee 只观察标量整数 ABI 输入 RSI 的 bit 19（and %esi, 0x80000）。
// 稀疏高位 EntryDemanded 必须传播到 caller call_in，并在两侧都按自然 ABI
// 宽度闭合成 i32 RSI 形参槽（而不是被 !hasLowBit 门控丢弃）。
bool testSparseHighBitAbiInputDemandPropagatesToCaller() {
  llvm::LLVMContext context;
  llvm::Module module("demand-sparse-highbit-abi-input", context);
  attachTestAbiWithInputs(module, {"RSI"});
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "sparse_highbit_abi_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "highbit_abi_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entry = loadRegister(builder, rsi, "RSI", "entry.rsi");
    llvm::Value *entry32 = builder.CreateTrunc(entry, i32, "entry.esi");
    llvm::Value *masked = builder.CreateAnd(
        entry32, llvm::ConstantInt::get(i32, 524288), "esi.bit19");
    builder.CreateStore(masked, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "highbit_abi_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    (void)loadRegister(builder, rsi, "RSI", "caller.rsi");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  const auto *calleeFacts = functionFacts(summary, "highbit_abi_callee");
  const auto *callerFacts = functionFacts(summary, "highbit_abi_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "sparse high-bit ABI demand facts missing");
  if (calleeFacts != nullptr) {
    const auto *rsiFacts = registerFacts(*calleeFacts, "RSI");
    ok &= expect(rsiFacts != nullptr &&
                     maskEquals(rsiFacts->EntryDemanded, 64, 0x80000ULL),
                 "callee sparse high-bit RSI demand was not recorded");
  }
  if (callerFacts != nullptr) {
    const auto *rsiFacts = registerFacts(*callerFacts, "RSI");
    ok &= expect(rsiFacts != nullptr &&
                     maskEquals(rsiFacts->EntryDemanded, 64, 0x80000ULL),
                 "sparse high-bit RSI demand did not propagate to the caller");
    const auto *observed = registerFacts(*callerFacts, "RSI");
    ok &= expect(observed != nullptr &&
                     maskEquals(observed->EntryObserved, 64, 0x80000ULL),
                 "caller did not observe the propagated call_in RSI channel");
  }
  const auto *calleeShape = functionShape(summary, "highbit_abi_callee");
  const auto *callerShape = functionShape(summary, "highbit_abi_caller");
  ok &= expect(calleeShape != nullptr && calleeShape->Params == 1 &&
                   calleeShape->ParamWidths.count("RSI") != 0 &&
                   calleeShape->ParamWidths.at("RSI") == 32,
               "callee sparse high-bit RSI did not form a natural i32 param");
  ok &= expect(callerShape != nullptr &&
                   callerShape->ParamWidths.count("RSI") != 0 &&
                   callerShape->ParamWidths.at("RSI") == 32,
               "caller propagated RSI demand did not form a natural i32 param");
  llvm::GlobalVariable *rsiGlobal = module.getGlobalVariable("RSI");
  llvm::Function *callerFn = module.getFunction("highbit_abi_caller");
  ok &= expect(callerFn != nullptr && rsiGlobal != nullptr,
               "sparse high-bit caller/RSI global missing");
  if (callerFn != nullptr && rsiGlobal != nullptr) {
    llvm::APInt covered = callInCoverage(*callerFn, rsiGlobal);
    ok &= expect(!(covered & llvm::APInt(64, 0x80000ULL)).isZero(),
                 "caller call_in channel did not cover RSI bit 19");
  }
  return ok &&
         verifyOk(module, "module failed verifier after sparse high-bit ABI "
                          "demand test");
}

// 正例（内部非 ABI 输入寄存器）：内部 callee 的 R10 原始入口读从 bit 0
// 开始（RawMayUseEntryMask[0]=true），但只观察稀疏高位 bit 19
// （and %r10d, 0x80000）。R10 不在 Abi.Inputs 中，但接口可改的内部函数
// 可经 isValueCarryingRegisterName 把它接成入口形参；Phase 2 必须允许该
// 稀疏高位需求传播到 caller call_in，且 Phase 3 必须在两侧都建出自然宽度
// i32 R10.arg，保证传播判据与建形参判据一致。
bool testSparseHighBitInternalNonAbiInputDemandAndParamAlign() {
  llvm::LLVMContext context;
  llvm::Module module("demand-sparse-highbit-r10-internal", context);
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "r10_sparse_highbit_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "r10_highbit_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entry = loadRegister(builder, r10, "R10", "entry.r10");
    llvm::Value *entry32 = builder.CreateTrunc(entry, i32, "entry.r10d");
    llvm::Value *masked = builder.CreateAnd(
        entry32, llvm::ConstantInt::get(i32, 524288), "r10d.bit19");
    builder.CreateStore(masked, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "r10_highbit_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    (void)loadRegister(builder, r10, "R10", "caller.r10");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  // 固定 Phase 1 原始结构效应：入口读从 bit 0 开始且覆盖整寄存器（含
  // bit 19），但值层使用只观察 bit 19。
  overrideRegisterSummaryMasks(*callee, "R10",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*caller, "R10",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  const auto *calleeFacts = functionFacts(summary, "r10_highbit_callee");
  const auto *callerFacts = functionFacts(summary, "r10_highbit_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "sparse high-bit R10 demand facts missing");
  if (calleeFacts != nullptr) {
    const auto *r10Facts = registerFacts(*calleeFacts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryDemanded, 64, 0x80000ULL),
                 "internal non-ABI callee sparse high-bit R10 demand was not "
                 "recorded");
  }
  if (callerFacts != nullptr) {
    const auto *r10Facts = registerFacts(*callerFacts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryDemanded, 64, 0x80000ULL),
                 "internal non-ABI sparse high-bit R10 demand did not "
                 "propagate to the caller");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryObserved, 64, 0x80000ULL),
                 "caller did not observe the propagated call_in R10 channel");
  }
  const auto *calleeShape = functionShape(summary, "r10_highbit_callee");
  const auto *callerShape = functionShape(summary, "r10_highbit_caller");
  ok &= expect(calleeShape != nullptr && calleeShape->Params == 1 &&
                   calleeShape->ParamWidths.count("R10") != 0 &&
                   calleeShape->ParamWidths.at("R10") == 32,
               "internal non-ABI callee R10 did not form a natural i32 param");
  ok &= expect(callerShape != nullptr &&
                   callerShape->ParamWidths.count("R10") != 0 &&
                   callerShape->ParamWidths.at("R10") == 32,
               "internal non-ABI caller R10 did not form a natural i32 param");
  llvm::GlobalVariable *r10Global = module.getGlobalVariable("R10");
  llvm::Function *callerFn = module.getFunction("r10_highbit_caller");
  ok &= expect(callerFn != nullptr && r10Global != nullptr,
               "internal non-ABI sparse high-bit caller/R10 global missing");
  if (callerFn != nullptr && r10Global != nullptr) {
    llvm::APInt covered = callInCoverage(*callerFn, r10Global);
    ok &= expect(!(covered & llvm::APInt(64, 0x80000ULL)).isZero(),
                 "caller call_in channel did not cover R10 bit 19");
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary rewriteSummary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  ok &= expect(rewriteSummary.RemainingBoundaryNodes == 0,
               "internal non-ABI sparse high-bit R10 left boundary nodes");
  callee = module.getFunction("r10_highbit_callee");
  caller = module.getFunction("r10_highbit_caller");
  ok &= expect(callee != nullptr && caller != nullptr,
               "internal non-ABI sparse high-bit R10 callee/caller missing");
  if (callee != nullptr && caller != nullptr) {
    ok &= expect(callee->arg_size() == 1 &&
                     callee->getArg(0)->getName().starts_with("R10") &&
                     callee->getArg(0)->getType()->isIntegerTy(32),
                 "Phase 3 did not build the internal non-ABI callee R10.arg");
    ok &= expect(caller->arg_size() == 1 &&
                     caller->getArg(0)->getName().starts_with("R10") &&
                     caller->getArg(0)->getType()->isIntegerTy(32),
                 "Phase 3 did not build the internal non-ABI caller R10.arg");
    bool sawCalleeCall = false;
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || call->getCalledFunction() != callee) {
        continue;
      }
      sawCalleeCall = true;
      ok &= expect(call->arg_size() == 1,
                   "internal non-ABI R10 callee callsite dropped the argument");
      if (call->arg_size() == 1 && caller->arg_size() == 1) {
        ok &= expect(call->getArgOperand(0) == caller->getArg(0),
                     "internal non-ABI R10 callsite did not forward the "
                     "caller R10 parameter");
      }
    }
    ok &= expect(sawCalleeCall,
                 "internal non-ABI R10 callee call is missing");
    ok &= expect(!hasRegisterLoad(*callee, "R10"),
                 "internal non-ABI R10 callee left an R10 register read");
    ok &= expect(!hasRegisterLoad(*caller, "R10"),
                 "internal non-ABI R10 caller left an R10 register read");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after sparse high-bit internal "
                  "non-ABI demand test");
}

// 负例：非 ABI 输入寄存器 R12 只读入口中段 [8:32) 时，!hasLowBit 门控必须
// 保持原样——不能在 caller call_in 上反向传播需求，也不能建出 R12 形参。
bool testMidRegisterNonAbiInputR12DoesNotPropagate() {
  llvm::LLVMContext context;
  llvm::Module module("demand-r12-mid-no-propagate", context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "r12_mid_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "r12_mid_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entryMid = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12, i24,
        24, 8, nullptr, "R12.mid.entry");
    llvm::Value *widened = builder.CreateZExt(entryMid, i64, "r12.mid.ext");
    builder.CreateStore(widened, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "r12_mid_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    // call_in 由本地常量承载，使 unaffected 防放大护栏不提前拦截，直接检验
    // 非 ABI 输入寄存器的 !hasLowBit 门控。
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r12, i64,
        64, 0, llvm::ConstantInt::get(i64, 0), "R12.call_in",
        /*callsiteId=*/1);
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  overrideRegisterSummaryMasks(*callee, "R12", llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*caller, "R12", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto *calleeFacts = functionFacts(summary, "r12_mid_callee");
  const auto *callerFacts = functionFacts(summary, "r12_mid_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "R12 mid-register facts missing");
  if (calleeFacts != nullptr) {
    const auto *r12Facts = registerFacts(*calleeFacts, "R12");
    ok &= expect(r12Facts != nullptr &&
                     maskEquals(r12Facts->EntryObserved, 64, 0xffffff00ULL),
                 "R12 mid-register observed bits were not recorded");
    ok &= expect(r12Facts != nullptr &&
                     maskEquals(r12Facts->EntryDemanded, 64, 0xffffff00ULL),
                 "R12 mid-register local demand mask changed unexpectedly");
  }
  if (callerFacts != nullptr) {
    const auto *r12Facts = registerFacts(*callerFacts, "R12");
    ok &= expect(r12Facts != nullptr &&
                     maskEquals(r12Facts->EntryDemanded, 64, 0),
                 "R12 mid-register demand propagated to the caller");
    ok &= expect(r12Facts != nullptr &&
                     maskEquals(r12Facts->EntryObserved, 64, 0),
                 "R12 mid-register caller call_in was observed");
  }
  const auto *calleeShape = functionShape(summary, "r12_mid_callee");
  ok &= expect(calleeShape != nullptr && calleeShape->Params == 0 &&
                   calleeShape->ParamWidths.count("R12") == 0,
               "R12 mid-register read created a callee parameter");
  return ok &&
         verifyOk(module, "module failed verifier after R12 mid-register "
                          "non-ABI demand test");
}

// 负例 5（防放大护栏）：Internal 函数 F 读了 R14 入口低 32 位，其唯一
// 调用者是未定义 R14 的 External 函数且 call_in 依赖该调用者入口 →
// F 不得把 R14 提升进 EntryDemanded（EntryObserved 仍如实记录低 32
// 位），防止向 External 调用者放大成多条寄存器读。
bool testUnaffectedEntryDemandBlockedAtExternalCaller() {
  llvm::LLVMContext context;
  llvm::Module module("demand-unaffected-external-block", context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unaffected_block_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "unaffected_leaf",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entryR14 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r14,
        i64, 64, 0, nullptr, "R14.entry");
    llvm::Value *low = builder.CreateTrunc(entryR14, i32, "r14.low");
    builder.CreateStore(low, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryR14 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r14,
        i64, 64, 0, nullptr, "R14.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r14,
        i64, 64, 0, entryR14, "R14.call_in", /*callsiteId=*/1);
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  overrideRegisterSummaryMasks(*callee, "R14",
                               llvm::APInt(64, 0xffffffffULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*caller, "R14",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *calleeFacts = functionFacts(summary, "unaffected_leaf");
  bool ok = expect(calleeFacts != nullptr, "unaffected leaf facts missing");
  if (calleeFacts != nullptr) {
    const auto *r14Facts = registerFacts(*calleeFacts, "R14");
    ok &= expect(r14Facts != nullptr, "unaffected leaf R14 facts missing");
    ok &= expect(r14Facts != nullptr &&
                     maskEquals(r14Facts->EntryObserved, 64, 0xffffffffULL),
                 "unaffected leaf R14 entry was not recorded as observed");
    ok &= expect(r14Facts != nullptr &&
                     maskEquals(r14Facts->EntryDemanded, 64, 0),
                 "unaffected R14 demand was promoted toward an External caller");
  }
  return ok && verifyOk(module,
                        "module failed verifier after unaffected external block");
}

// 负例 6（防放大护栏·回调根）：无任何内部调用者的 Internal 回调根函数
// 读了 R14 入口低 32 位并存入全局（有真实入口观察）→ EntryObserved
// 非零，但不得提升进 EntryDemanded==0。外部/间接调用点不可能为它改
// 签名传 Abi.Unaffected 的 R14，否则 qsort 比较器一类 @llvm.used 回调
// 会被凭空加上假 R14.arg 形参。
bool testUnaffectedEntryDemandBlockedAtCallbackRoot() {
  llvm::LLVMContext context;
  llvm::Module module("demand-unaffected-callback-root", context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unaffected_callback_root_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  // Internal 回调根：本 module 中无任何函数（直接）调用它，Callers 里
  // 不存在它的条目，只能被外部/间接调用。
  llvm::Function *callback = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "unaffected_callback_root", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callback));
    llvm::Value *entryR14 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r14,
        i64, 64, 0, nullptr, "R14.entry");
    llvm::Value *low = builder.CreateTrunc(entryR14, i32, "r14.low");
    builder.CreateStore(low, sink);
    builder.CreateRetVoid();
  }

  overrideRegisterSummaryMasks(*callback, "R14",
                               llvm::APInt(64, 0xffffffffULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *callbackFacts =
      functionFacts(summary, "unaffected_callback_root");
  bool ok =
      expect(callbackFacts != nullptr, "unaffected callback root facts missing");
  if (callbackFacts != nullptr) {
    const auto *r14Facts = registerFacts(*callbackFacts, "R14");
    ok &= expect(r14Facts != nullptr, "unaffected callback root R14 facts missing");
    ok &= expect(r14Facts != nullptr &&
                     maskEquals(r14Facts->EntryObserved, 64, 0xffffffffULL),
                 "unaffected callback root R14 entry was not recorded as observed");
    ok &= expect(r14Facts != nullptr &&
                     maskEquals(r14Facts->EntryDemanded, 64, 0),
                 "unaffected R14 demand was promoted on a callerless callback root");
  }
  return ok && verifyOk(
                 module,
                 "module failed verifier after unaffected callback root block");
}

// 逃逸帧上的多跳 callee-saved 重保存：entry 存 +80/+88 → 分支 reload → PHI
// → 重存 +96（并复用 +80）以及 32 位拆分 OR 重组重存 +104、Select 重存
// +112。所有值都只来自同一个 preserved 寄存器入口，Phase 2 必须全部豁免，
// 不能把重保存当成新的观察根。
bool testMultiHopCalleeSavedResaveIsProven() {
  llvm::LLVMContext context;
  llvm::Module module("demand-multihop-resave", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "multihop_condition");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "multihop_escape_sink", module);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "multihop_resave", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", function);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::AllocaInst *frame = nullptr;
  llvm::Value *entryRbx = nullptr;
  llvm::Value *entryRBP = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx, i64,
        64, 0, nullptr, "RBX.entry");
    entryRBP = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbp, i64,
        64, 0, nullptr, "RBP.entry");
    frame = builder.CreateAlloca(llvm::ArrayType::get(i8, 256), nullptr,
                                 "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *savedRbx = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(80)}, "frame.saved_rbx");
    llvm::Value *savedRBP = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(88)}, "frame.saved_rbp");
    builder.CreateStore(entryRbx, savedRbx);
    builder.CreateStore(entryRBP, savedRBP);
    llvm::Value *take = builder.CreateLoad(i1, condition, "entry.take");
    builder.CreateCondBr(take, left, right);
  }

  llvm::Value *leftRbx = nullptr;
  llvm::Value *leftRBP = nullptr;
  {
    llvm::IRBuilder<> builder(left);
    llvm::Value *slot80 = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(80)}, "left.slot80");
    llvm::Value *slot88 = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(88)}, "left.slot88");
    leftRbx = builder.CreateLoad(i64, slot80, "left.rbx");
    leftRBP = builder.CreateLoad(i64, slot88, "left.rbp");
    builder.CreateBr(merge);
  }

  llvm::Value *rightRbx = nullptr;
  llvm::Value *rightRBP = nullptr;
  {
    llvm::IRBuilder<> builder(right);
    llvm::Value *slot80 = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(80)}, "right.slot80");
    llvm::Value *slot88 = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(88)}, "right.slot88");
    rightRbx = builder.CreateLoad(i64, slot80, "right.rbx");
    rightRBP = builder.CreateLoad(i64, slot88, "right.rbp");
    builder.CreateBr(merge);
  }

  {
    llvm::IRBuilder<> builder(merge);
    llvm::PHINode *rbxPhi = builder.CreatePHI(i64, 2, "rbx.phi");
    rbxPhi->addIncoming(leftRbx, left);
    rbxPhi->addIncoming(rightRbx, right);
    llvm::PHINode *rbpPhi = builder.CreatePHI(i64, 2, "rbp.phi");
    rbpPhi->addIncoming(leftRBP, left);
    rbpPhi->addIncoming(rightRBP, right);

    // 已释放的 +80 复用作普通局部变量；它只应在 load 之后的到达写扫描中
    // 出现，不能污染多跳保存链的证明。
    llvm::Value *reused = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(80)}, "frame.reused");
    builder.CreateStore(llvm::ConstantInt::get(i64, 0x1234), reused);

    llvm::Value *resavedRbx = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(96)}, "frame.resaved_rbx");
    builder.CreateStore(rbxPhi, resavedRbx);

    // 32 位拆分 + 常量移位 + OR 重组后再次保存。
    llvm::Value *low = builder.CreateTrunc(rbxPhi, i32, "rbx.low");
    llvm::Value *highShift =
        builder.CreateLShr(rbxPhi, llvm::ConstantInt::get(i64, 32),
                           "rbx.high.shift");
    llvm::Value *high = builder.CreateTrunc(highShift, i32, "rbx.high");
    llvm::Value *high64 = builder.CreateZExt(high, i64, "rbx.high.ext");
    llvm::Value *highShifted =
        builder.CreateShl(high64, llvm::ConstantInt::get(i64, 32),
                          "rbx.high.back");
    llvm::Value *low64 = builder.CreateZExt(low, i64, "rbx.low.ext");
    llvm::Value *combined =
        builder.CreateOr(highShifted, low64, "rbx.recombined");
    llvm::Value *resavedSplit = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(104)}, "frame.resaved_split");
    builder.CreateStore(combined, resavedSplit);

    // Select 的两条臂分别来自 PHI 和原始入口，但都指向同一个 preserved RBP。
    llvm::Value *take = builder.CreateLoad(i1, condition, "merge.take");
    llvm::Value *selectedRBP =
        builder.CreateSelect(take, rbpPhi, entryRBP, "rbp.preserved.select");
    llvm::Value *resavedSelect = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(112)}, "frame.resaved_select");
    builder.CreateStore(selectedRBP, resavedSelect);

    llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
    llvm::Value *escaped =
        builder.CreateAdd(frameInt, builder.getInt64(160), "frame.int.escape");
    builder.CreateCall(escapeSink, {escaped});
    builder.CreateRetVoid();
  }

  overrideRegisterSummaryMasks(*function, "RBX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*function, "RBP", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "multihop_resave");
  bool ok = expect(facts != nullptr, "multihop resave facts missing");
  if (facts != nullptr) {
    for (llvm::StringRef name : {"RBX", "RBP"}) {
      const auto *regFacts = registerFacts(*facts, name);
      ok &= expect(regFacts != nullptr,
                   "multihop resave register facts missing");
      ok &= expect(regFacts != nullptr &&
                       maskEquals(regFacts->EntryDemanded, 64, 0),
                   "multi-hop callee-saved resave was not proven preserved");
      ok &= expect(regFacts != nullptr &&
                       maskEquals(regFacts->EntryObserved, 64, 0),
                   "multi-hop callee-saved resave observed the entry value");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after multi-hop resave");
}

// 2 跳根函数 root -> mid -> qfree/delete(void)：mid 既有早退返回常量的
// 路径，也有退前调用已知 void 外部函数的路径。根函数任意一条低字节出口
// 只来自 known-void clobber 就足以判定它没有返回值，必须递归走
// AnyKnownVoidClobberPath，而不能被 mid 的早退常量路径否决。
bool testTransitiveKnownVoidInternalHelperSkipsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-transitive-void-helper", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "transitive_void_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee deleteVoid = module.getOrInsertFunction(
      "_ZdlPv",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));

  llvm::Function *mid = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "transitive_void_mid",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", mid);
  llvm::BasicBlock *early = llvm::BasicBlock::Create(context, "early", mid);
  llvm::BasicBlock *dealloc =
      llvm::BasicBlock::Create(context, "dealloc", mid);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    builder.CreateCondBr(take, dealloc, early);

    llvm::IRBuilder<> earlyBuilder(early);
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0x1234), "RAX.exit.early");
    earlyBuilder.CreateRetVoid();

    llvm::IRBuilder<> deallocBuilder(dealloc);
    deallocBuilder.CreateCall(deleteVoid,
                              {llvm::ConstantPointerNull::get(ptrType)});
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        deallocBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut,
        rax, i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.delete");
    notdec::bin2llvm::createNativeRegisterBoundary(
        deallocBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64, 64, 0, post, "RAX.exit.delete");
    deallocBuilder.CreateRetVoid();
  }

  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "transitive_void_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    builder.CreateCall(mid);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.mid");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  // mid 既能改写 RAX（早退常量 / delete clobber），入口值也可能透传。
  overrideRegisterSummaryMasks(*mid, "RAX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));
  // root 的入口低字节不可能到达出口；高位也不满足判据 A/B。
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0xffffffff00000000ULL),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto liveOut = [&](llvm::StringRef name, uint64_t expected,
                     const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "transitive void facts missing")) {
      return false;
    }
    const auto *raxFacts = registerFacts(*facts, "RAX");
    if (!expect(raxFacts != nullptr, "transitive void RAX facts missing")) {
      return false;
    }
    return expect(maskEquals(raxFacts->LiveOut, 64, expected), message);
  };

  bool ok = true;
  ok &= liveOut("transitive_void_root", 0,
                "root of a transitive known-void helper got ABI return live-out");
  ok &= liveOut("transitive_void_mid", 0,
                "transitive known-void helper leaked ABI return live-out");
  return ok && verifyOk(
                   module,
                   "module failed verifier after transitive void helper");
}

// 根 bool 返回：低 8 位由本地计算定值，出口 [8:32) 来自调用后非主整型输出
// 寄存器 RDX 的 call_out clobber。RDX 是 ABI 整型输出但不是主返回寄存器；
// 该高位垃圾不能当成返回值观察，LiveOut[RAX] 必须收窄到低 8 位，且不能
// 拉出子函数的 RDX 返回槽。
bool testRootBoolReturnWithNonPrimaryCallOutUpperBitsNarrowsToI8() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-non-primary-callout", context);
  module.setDataLayout("e-p:64:64");
  attachMultiOutputTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RSP");
  auto *boolSource = new llvm::GlobalVariable(
      module, i8, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "non_primary_bool_source");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "non_primary_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "non_primary_helper",
      module);
  llvm::IRBuilder<>(llvm::BasicBlock::Create(context, "entry", helper))
      .CreateRetVoid();

  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "non_primary_callout_root", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", root);
  llvm::BasicBlock *zeroBlock =
      llvm::BasicBlock::Create(context, "zero", root);
  llvm::BasicBlock *merge = llvm::BasicBlock::Create(context, "merge", root);

  llvm::Value *lowSource = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *byte = builder.CreateLoad(i8, boolSource, "bool.low");
    llvm::Value *wide = builder.CreateZExt(byte, i64, "bool.low.ext");
    lowSource = builder.CreateAnd(wide, llvm::ConstantInt::get(i64, 0xff),
                                  "bool.low.masked");
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    builder.CreateCondBr(take, callBlock, zeroBlock);
  }
  llvm::Value *highValue = nullptr;
  {
    llvm::IRBuilder<> builder(callBlock);
    llvm::CallInst *call = builder.CreateCall(helper);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RDX.call_out",
        /*callsiteId=*/1);
    llvm::Value *shifted =
        builder.CreateLShr(post, llvm::ConstantInt::get(i64, 8), "rdx.high");
    highValue = builder.CreateTrunc(shifted, i24, "rdx.high.trunc");
    builder.CreateBr(merge);
  }
  {
    llvm::IRBuilder<> builder(zeroBlock);
    builder.CreateBr(merge);
  }
  {
    llvm::IRBuilder<> builder(merge);
    llvm::PHINode *upper = builder.CreatePHI(i24, 2, "upper.phi");
    upper->addIncoming(highValue, callBlock);
    upper->addIncoming(llvm::ConstantInt::get(i24, 0), zeroBlock);
    llvm::Value *upper64 = builder.CreateZExt(upper, i64, "upper.ext");
    llvm::Value *upperShifted =
        builder.CreateShl(upper64, llvm::ConstantInt::get(i64, 8),
                          "upper.shifted");
    llvm::Value *combined =
        builder.CreateOr(lowSource, upperShifted, "bool.return");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, combined, "RAX.exit");
    builder.CreateRetVoid();
  }

  // 子函数可能改写 RDX 的高位；根函数的 RAX 低字节由本地计算定值，入口
  // 低字节也不可能到达出口。
  overrideRegisterSummaryMasks(*helper, "RDX", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0xffffff00ULL));
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *rootFacts = functionFacts(summary, "non_primary_callout_root");
  const auto *helperFacts = functionFacts(summary, "non_primary_helper");
  bool ok = true;
  ok &= expect(rootFacts != nullptr, "non-primary callout root facts missing");
  ok &= expect(helperFacts != nullptr, "non-primary helper facts missing");
  if (rootFacts != nullptr) {
    const auto *raxFacts = registerFacts(*rootFacts, "RAX");
    ok &= expect(raxFacts != nullptr, "non-primary callout RAX facts missing");
    ok &= expect(
        raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, 0xff),
        "RDX call-out upper garbage was not narrowed to an i8 RAX return");
  }
  if (helperFacts != nullptr) {
    const auto *rdxFacts = registerFacts(*helperFacts, "RDX");
    ok &= expect(rdxFacts != nullptr, "non-primary helper RDX facts missing");
    ok &= expect(rdxFacts != nullptr &&
                     maskEquals(rdxFacts->LiveOut, 64, 0),
                 "narrowed bool root still pulled a RDX return live-out");
  }
  return ok && verifyOk(module,
                        "module failed verifier after RDX call-out narrowing");
}

enum class SelfEntryBoolShape { And, Or, Add };

// 判据 C 的公共夹具：根函数返回 RAX。正例复现 `setcc al; setcc dl;
// and/or eax, edx; ret`——高位经 `and i32 %entry32, -256` + `or` 进入
// 32 位合并，低 8 位由本地 bool 计算；负例让低 8 位也来自 RAX.entry
// （`add i32 %entry32, %other`），必须保持完整返回活跃性。
bool runSelfEntryBoolReturnCase(llvm::StringRef moduleName,
                                llvm::StringRef functionName,
                                SelfEntryBoolShape shape, bool expectNarrow,
                                const char *liveMessage,
                                const char *entryMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *boolSource = new llvm::GlobalVariable(
      module, i8, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "self_entry_bool_source");
  auto *otherSource = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "self_entry_other_source");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", root));

  llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rax, i64,
      64, 0, nullptr, "RAX.entry");
  llvm::Value *entry32 = builder.CreateTrunc(entry, i32, "RAX.entry.low32");
  llvm::Value *combined = nullptr;
  if (shape == SelfEntryBoolShape::Add) {
    llvm::Value *other = builder.CreateLoad(i32, otherSource, "bool.other");
    combined = builder.CreateAdd(entry32, other, "RAX.entry.add");
  } else {
    llvm::Value *boolByte = builder.CreateLoad(i8, boolSource, "bool.low");
    llvm::Value *boolWide = builder.CreateZExt(boolByte, i32, "bool.low.ext");
    llvm::Value *upperMasked = builder.CreateAnd(
        entry32, llvm::ConstantInt::get(i32, 0xffffff00ULL),
        "RAX.entry.upper");
    llvm::Value *merged =
        builder.CreateOr(upperMasked, boolWide, "RAX.entry.bool");
    llvm::Value *other = builder.CreateLoad(i32, otherSource, "bool.other");
    combined = shape == SelfEntryBoolShape::And
                   ? builder.CreateAnd(merged, other, "bool.and")
                   : builder.CreateOr(merged, other, "bool.or");
  }
  llvm::Value *low = builder.CreateTrunc(combined, i8, "RAX.exit.low.value");
  llvm::Value *highShift = builder.CreateLShr(
      combined, llvm::ConstantInt::get(i32, 8), "RAX.exit.high.shift");
  llvm::Value *high = builder.CreateTrunc(highShift, i24, "RAX.exit.high");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i8, 8,
      0, low, "RAX.exit.low");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i24,
      24, 8, high, "RAX.exit.high");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i32,
      32, 32, llvm::ConstantInt::get(i32, 0), "RAX.exit.top");
  builder.CreateRetVoid();

  // 结构效应事实：入口 [8:32) 被读、低字节未被读；低字节已定值。
  overrideRegisterSummaryMasks(*root, "RAX",
                               llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "self-entry bool return facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr,
                 "self-entry bool return RAX facts missing");
    uint64_t expectedLiveOut = expectNarrow ? 0xffULL : ~0ULL;
    ok &= expect(
        raxFacts != nullptr &&
            maskEquals(raxFacts->LiveOut, 64, expectedLiveOut),
        liveMessage);
    if (expectNarrow) {
      ok &= expect(raxFacts != nullptr &&
                       maskEquals(raxFacts->EntryDemanded, 64, 0),
                   entryMessage);
    }
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after self-entry bool return");
}

// 正例 1：复现 FUN_28e570 的 `and eax, edx`。RAX.entry 高 24 位经
// `and i32 %2, -256` + `or` 后进入 32 位 and，出口 [8:32) 被自身入口污染，
// 但低 8 位是本地 bool 计算。LiveOut(RAX) 必须收窄为 0xFF。
bool testSelfEntryBoolReturnAndShapeNarrowsToI8() {
  return runSelfEntryBoolReturnCase(
      "demand-self-entry-bool-and", "self_entry_bool_and",
      SelfEntryBoolShape::And, /*expectNarrow=*/true,
      "self-entry and bool return was not narrowed to i8",
      "self-entry and bool return demanded an RAX entry param");
}

// 正例 2：复现 FUN_28e590 的 `or eax, edx`。高位同样只来自 RAX.entry，
// 低 8 位本地定值，LiveOut(RAX) 必须收窄为 0xFF。
bool testSelfEntryBoolReturnOrShapeNarrowsToI8() {
  return runSelfEntryBoolReturnCase(
      "demand-self-entry-bool-or", "self_entry_bool_or",
      SelfEntryBoolShape::Or, /*expectNarrow=*/true,
      "self-entry or bool return was not narrowed to i8",
      "self-entry or bool return demanded an RAX entry param");
}

// 负例：低 8 位也受 RAX.entry 影响（`add i32 %RAX.entry, %other`，没有
// -256 掩码把入口高位与低字节隔开），不能触发窄化，必须保留完整 LiveOut。
bool testSelfEntryBoolReturnWithEntryLowByteKeepsFullLiveOut() {
  return runSelfEntryBoolReturnCase(
      "demand-self-entry-bool-low-entry", "self_entry_bool_low_entry",
      SelfEntryBoolShape::Add, /*expectNarrow=*/false,
      "low-byte entry dependency incorrectly narrowed RAX live-out", nullptr);
}

// 外部 vararg 调用点：!notdec.external_inputs 声明 fixed=3 (RDI/RSI/RDX)、
// vararg=1。第 6 个 ABI 输入槽 R9 上的同寄存器未触碰入口值（%R9.entry）是
// 未改动的透传、不是实参证据，不能拉起 R9 的入口形参（跨寄存器 Entry 拷贝
// 则相反，见 testCrossFunctionExternalVarArgEntryCopyDemandsCallerParam）；
// 第 4 槽 RCX 上的本地计算仍必须观察。
bool testExternalVarArgSameRegisterEntryTailDoesNotDemandEntry() {
  llvm::LLVMContext context;
  llvm::Module module("demand-external-vararg-tail", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  // metadata 形状按 unit 名解析，引用到的 ABI 寄存器必须存在。
  createRegisterGlobal(module, "RDI");
  createRegisterGlobal(module, "RSI");
  createRegisterGlobal(module, "RDX");

  llvm::Function *error = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::ExternalLinkage, "error", module);

  llvm::NamedMDNode *externalInputs =
      module.getOrInsertNamedMetadata("notdec.external_inputs");
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "callee=error"),
      llvm::MDString::get(context, "fixed=3"),
      llvm::MDString::get(context, "vararg=1"),
      llvm::MDString::get(context, "maxargs=6"),
      llvm::MDString::get(context, "inputs=R,RDI,,0,0,0,0,64,0;"
                                   "R,RSI,,0,0,0,0,64,0;"
                                   "R,RDX,,0,0,0,0,64,0"),
  };
  externalInputs->addOperand(llvm::MDNode::get(context, fields));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "external_vararg_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  // 同寄存器 entry：R9 槽里就是 R9 自己的入口值，本函数从未改写它。
  llvm::Value *r9Entry = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9,
      i64Type, 64, 0, nullptr, "R9.entry");
  llvm::Value *r8Entry = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r8, i64Type,
      64, 0, nullptr, "R8.entry");
  llvm::Value *localArg = builder.CreateAdd(
      r8Entry, llvm::ConstantInt::get(i64Type, 1), "RCX.local");
  llvm::CallInst *call = builder.CreateCall(error->getFunctionType(), error);
  constexpr uint64_t callsiteId = 1;
  notdec::bin2llvm::setNativeRegisterCallsiteId(*call, callsiteId);
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r9, i64Type,
      64, 0, r9Entry, "R9.call_in", callsiteId);
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
      i64Type, 64, 0, localArg, "RCX.call_in", callsiteId);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "external_vararg_caller");
  bool ok = expect(facts != nullptr, "external vararg caller facts missing");
  if (facts != nullptr) {
    const auto *r9Facts = registerFacts(*facts, "R9");
    ok &= expect(r9Facts == nullptr || r9Facts->EntryDemanded.isZero(),
                 "same-register untouched external vararg tail demanded an "
                 "R9 entry param");
    const auto *r8Facts = registerFacts(*facts, "R8");
    ok &= expect(r8Facts != nullptr && !r8Facts->EntryDemanded.isZero(),
                 "local definition in the external vararg tail was not "
                 "observed");
  }
  return ok && verifyOk(module,
                        "module failed verifier after external vararg tail");
}

// Phase 1 已接受并标记的 vararg 尾巴（入口值经 callee-saved 转发后本地 SSA
// 就是同寄存器 entry）：Phase 2 必须放行并拉出入口形参；未带标记的同寄存器
// entry 仍按上面的负例拒绝。
bool testExternalVarArgMarkedEntryTailDemandsEntry() {
  llvm::LLVMContext context;
  llvm::Module module("demand-external-vararg-marked-tail", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  createRegisterGlobal(module, "RDI");
  createRegisterGlobal(module, "RSI");
  createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");

  llvm::Function *error = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::NamedMDNode *externalInputs =
      module.getOrInsertNamedMetadata("notdec.external_inputs");
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "callee=error"),
      llvm::MDString::get(context, "fixed=3"),
      llvm::MDString::get(context, "vararg=1"),
      llvm::MDString::get(context, "maxargs=6"),
      llvm::MDString::get(context, "inputs=R,RDI,,0,0,0,0,64,0;"
                                   "R,RSI,,0,0,0,0,64,0;"
                                   "R,RDX,,0,0,0,0,64,0"),
  };
  externalInputs->addOperand(llvm::MDNode::get(context, fields));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "external_vararg_marked_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *r9Entry = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9,
      i64Type, 64, 0, nullptr, "R9.entry");
  llvm::CallInst *call = builder.CreateCall(error->getFunctionType(), error);
  constexpr uint64_t callsiteId = 1;
  notdec::bin2llvm::setNativeRegisterCallsiteId(*call, callsiteId);
  llvm::CallInst *callIn =
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r9,
          i64Type, 64, 0, r9Entry, "R9.call_in", callsiteId);
  callIn->setMetadata("notdec.vararg_forwarded_entry",
                      llvm::MDNode::get(context, {}));
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto *facts = functionFacts(summary, "external_vararg_marked_caller");
  bool ok = expect(facts != nullptr,
                   "marked vararg caller facts missing");
  if (facts != nullptr) {
    const auto *r9Facts = registerFacts(*facts, "R9");
    ok &= expect(r9Facts != nullptr && !r9Facts->EntryDemanded.isZero(),
                 "phase 2 rejected a Phase 1 marked vararg tail entry");
  }
  const auto *shape = functionShape(summary, "external_vararg_marked_caller");
  ok &= expect(shape != nullptr && shape->ParamWidths.count("R9") != 0,
               "phase 2 shape is missing the marked R9 vararg tail parameter");
  return ok && verifyOk(module,
                        "module failed verifier after marked vararg tail");
}

// 跨函数外部变参尾巴：caller（入口 %R8）调用 callee（%RDI、%R9），callee 把
// 入口 %R9 搬进 %RCX 作为已知外部变参 @error(i64,i64,i64,...) 的第 4 个
// 变参。Phase 2 的变参尾巴初始观察必须接受跨寄存器 Entry 拷贝
// entry(@R9) → call_in(@RCX)，把 R9 提升为 callee 形参，再沿调用点的
// call_in(@R9, entry(@R8)) 反传成 caller 的 R8 形参。否则 callee 只能在
// Phase 3 事后追加 R9 形参，caller 没有对应形参只能传 0。
bool testCrossFunctionExternalVarArgEntryCopyDemandsCallerParam() {
  llvm::LLVMContext context;
  llvm::Module module("demand-cross-function-vararg-entry-copy", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  // @error 的已知原型 fixed=3（RDI/RSI/RDX）：三个 unit 必须存在。
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "cross_function_vararg_sink");

  llvm::Function *error = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::ExternalLinkage, "error", module);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "cross_function_vararg_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *fmt = loadRegister(builder, rdi, "RDI", "fmt");
    builder.CreateStore(fmt, sink);
    // error 的第 2/3 个固定参数是本地常量（真实代码里会显式写入），
    // 只有 RDI 走入口形参，R9 走第 4 个变参槽。
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 1), "RSI");
    storeRegister(builder, rdx, llvm::ConstantInt::get(i64Type, 0), "RDX");
    // callee 显式把入口 %R9 搬进 %RCX 作为 @error 的第 4 个变参。
    storeRegister(builder, rcx,
                  loadRegister(builder, r9, "R9", "r9.entry"), "RCX");
    builder.CreateCall(error->getFunctionType(), error);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "cross_function_vararg_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    // caller 把自己的入口 %R8 搬进 %R9 传给 callee 的第 2 个形参。
    storeRegister(builder, r9,
                  loadRegister(builder, r8, "R8", "r8.entry"), "R9");
    builder.CreateCall(callee);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  const auto *calleeFacts =
      functionFacts(summary, "cross_function_vararg_callee");
  const auto *callerFacts =
      functionFacts(summary, "cross_function_vararg_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "cross-function vararg demand facts missing");
  if (calleeFacts != nullptr) {
    const auto *r9Facts = registerFacts(*calleeFacts, "R9");
    ok &= expect(r9Facts != nullptr && !r9Facts->EntryDemanded.isZero(),
                 "cross-register Entry vararg tail did not demand the callee "
                 "R9 entry parameter");
  }
  if (callerFacts != nullptr) {
    const auto *r8Facts = registerFacts(*callerFacts, "R8");
    ok &= expect(r8Facts != nullptr && !r8Facts->EntryDemanded.isZero(),
                 "callee R9 demand was not propagated back to the caller R8 "
                 "entry parameter");
  }
  // Phase 2 的签名形状必须已经含 callee 的 R9 槽（而不是等 Phase 3 追加）。
  const auto *calleeShape = functionShape(summary, "cross_function_vararg_callee");
  const auto *callerShape = functionShape(summary, "cross_function_vararg_caller");
  ok &= expect(calleeShape != nullptr && calleeShape->Params == 2 &&
                   calleeShape->ParamWidths.count("R9") != 0,
               "callee phase 2 shape is missing the R9 register parameter");
  ok &= expect(callerShape != nullptr && callerShape->ParamWidths.count("R8") != 0,
               "caller phase 2 shape is missing the R8 register parameter");
  // 调用点的入口通道必须由 call_in(@R9, entry(@R8)) 完整承载，不能留到
  // Phase 3 补寄存器读。
  llvm::Function *callerFn = module.getFunction("cross_function_vararg_caller");
  llvm::GlobalVariable *r9Global = module.getGlobalVariable("R9");
  ok &= expect(callerFn != nullptr && r9Global != nullptr &&
                   callInCoverage(*callerFn, r9Global).isAllOnes(),
               "cross-function callee callsite is missing an R9 entry "
               "channel");
  ok &= expect(summary.MissingEntryChannelBits == 0,
               "cross-function vararg demand left missing entry channel bits");
  return ok &&
         verifyOk(module,
                  "module failed verifier after cross-function vararg demand");
}

// 非 vararg caller 连续两次调用内部 vararg callee（fixed_gp=1）。第二次
// call_in(@RCX) 携带第一次调用的 call_out(@RCX)，值不是本地定义：caller
// 不把 RCX 当形参时不能观察它，否则会把 callee 的 RCX 拉进返回槽；caller
// 自己使用 RCX 形参时，延迟的 call_in 必须在 EntryDemanded 的 bit 0 进入
// 形参掩码后唤醒。
bool runInternalVarArgCallOutTailCase(bool callerUsesRcx) {
  llvm::LLVMContext context;
  llvm::Module module(callerUsesRcx ? "demand-internal-vararg-used"
                                   : "demand-internal-vararg-unused",
                      context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "internal_vararg_tail_sink");

  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, "internal_vararg_callee", module);
  callee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=1")}));
  {
    llvm::IRBuilder<> cb(llvm::BasicBlock::Create(context, "entry", callee));
    cb.CreateStore(loadRegister(cb, rdi, "RDI", "fmt"), sink);
    // callee 写 RCX，调用点才会出现 call_out(@RCX)。
    storeRegister(cb, rcx, llvm::ConstantInt::get(i64Type, 0x55), "RCX");
    cb.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      callerUsesRcx ? "vararg_caller_uses_rcx" : "vararg_caller_plain",
      module);
  {
    llvm::IRBuilder<> cb(llvm::BasicBlock::Create(context, "entry", caller));
    if (callerUsesRcx) {
      cb.CreateStore(loadRegister(cb, rcx, "RCX", "caller.rcx"), sink);
    }
    cb.CreateCall(callee);
    cb.CreateCall(callee);
    cb.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  // 局部 SSA 只为 callee 固定形参生成 call_in；这里手工补上第二次调用
  // 携带第一次 call_out(@RCX) 的变参尾巴证据。
  llvm::Function *calleeFn = module.getFunction("internal_vararg_callee");
  llvm::Function *callerFn = module.getFunction(
      callerUsesRcx ? "vararg_caller_uses_rcx" : "vararg_caller_plain");
  std::vector<llvm::CallBase *> calleeCalls;
  if (callerFn != nullptr && calleeFn != nullptr) {
    for (llvm::Instruction &inst : llvm::instructions(*callerFn)) {
      auto *cb = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (cb != nullptr && cb->getCalledFunction() == calleeFn) {
        calleeCalls.push_back(cb);
      }
    }
  }
  bool ok = expect(calleeFn != nullptr && callerFn != nullptr &&
                       calleeCalls.size() == 2,
                   "internal vararg calls were not built");
  if (ok) {
    uint64_t firstId =
        notdec::bin2llvm::getNativeRegisterCallsiteId(*calleeCalls[0]);
    uint64_t secondId =
        notdec::bin2llvm::getNativeRegisterCallsiteId(*calleeCalls[1]);
    llvm::Value *firstRcxCallOut = nullptr;
    for (llvm::Instruction &inst : llvm::instructions(*callerFn)) {
      auto *node = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (node == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*node);
      if (info &&
          info->Kind ==
              notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut &&
          info->Global == rcx && info->CallsiteId == firstId) {
        firstRcxCallOut = node;
        break;
      }
    }
    ok &= expect(firstRcxCallOut != nullptr,
                 "first internal vararg call has no RCX call_out");
    if (firstRcxCallOut != nullptr) {
      llvm::IRBuilder<> callBuilder(calleeCalls[1]);
      notdec::bin2llvm::createNativeRegisterBoundary(
          callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
          rcx, i64Type, 64, 0, firstRcxCallOut, "RCX.call_in", secondId);
    }
  }
  if (!ok) {
    return false;
  }
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);

  const auto *calleeFacts =
      functionFacts(summary, "internal_vararg_callee");
  const auto *callerFacts =
      functionFacts(summary, callerUsesRcx ? "vararg_caller_uses_rcx"
                                          : "vararg_caller_plain");
  ok &= expect(calleeFacts != nullptr && callerFacts != nullptr,
               "internal vararg tail facts missing");
  if (calleeFacts != nullptr) {
    const auto *rcxFacts = registerFacts(*calleeFacts, "RCX");
    // Tier 2 非 ABI 返回槽：内部 vararg call_in 尾巴是 Soft 观察，即使
    // caller 自己的 RCX 形参被使用、延迟通道被唤醒，也不能驱动 callee 的
    // 非 ABI RCX 返回槽。
    ok &= expect(rcxFacts == nullptr || rcxFacts->LiveOut.isZero(),
                 "soft internal vararg call_in tail drove callee RCX "
                 "live-out");
  }
  if (callerFacts != nullptr) {
    const auto *callerRcx = registerFacts(*callerFacts, "RCX");
    if (callerUsesRcx) {
      ok &= expect(callerRcx != nullptr &&
                       !callerRcx->EntryDemanded.isZero(),
                   "caller RCX formal was not demanded by its own use");
      ok &= expect(callerRcx != nullptr &&
                       !callerRcx->BoundaryRead.isZero(),
                   "deferred internal vararg call_in was not woken into a "
                   "caller boundary read");
    } else {
      ok &= expect(callerRcx == nullptr ||
                       callerRcx->EntryDemanded.isZero(),
                   "plain caller grew an RCX entry param from the vararg tail");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after internal vararg call_out tail");
}

bool testInternalVarArgSkipsCallOutTailWhenCallerDoesNotUseReg() {
  bool ok = runInternalVarArgCallOutTailCase(/*callerUsesRcx=*/false);
  ok &= runInternalVarArgCallOutTailCase(/*callerUsesRcx=*/true);
  return ok;
}

// helper 在 RAX 返回 64 位值；caller 把 helper 的 call_out(@RAX) 跨寄存器搬进
// call_in(@R9) 作为内部 vararg callee（fixed_gp=1）的 ... 尾巴。跨寄存器
// CallOut 是调用者显式搬运的本地定义，必须作为初始观察值保留，否则 helper
// 的 LiveOut(RAX) 会被误判为 0 或被截成 i32。
bool testInternalVarArgCrossRegisterCallOutMoveIsObserved() {
  llvm::LLVMContext context;
  llvm::Module module("demand-internal-vararg-cross-register-callout", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX", "R8", "R9"});
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  for (llvm::StringRef name : {"RSI", "RDX", "RCX", "R8"}) {
    createRegisterGlobal(module, name.str());
  }
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "cross_register_callout_sink");

  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "rax_value_helper", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", helper));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0,
        llvm::ConstantInt::get(i64Type, 0x1122334455667788ULL), "RAX.exit");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*helper, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, true),
      llvm::GlobalValue::InternalLinkage, "internal_vararg_callee", module);
  callee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=1")}));
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    builder.CreateStore(loadRegister(builder, rdi, "RDI", "fmt"), sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "cross_register_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *helperCall = builder.CreateCall(helper);
    constexpr uint64_t helperCallId = 0x11;
    notdec::bin2llvm::setNativeRegisterCallsiteId(*helperCall, helperCallId);
    llvm::Value *callOut = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0), "RAX.call_out",
        helperCallId);
    llvm::CallInst *varArgCall = builder.CreateCall(callee);
    constexpr uint64_t varArgCallId = 0x22;
    notdec::bin2llvm::setNativeRegisterCallsiteId(*varArgCall, varArgCallId);
    llvm::IRBuilder<> callInBuilder(varArgCall);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r9,
        i64Type, 64, 0, callOut, "R9.call_in", varArgCallId);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *helperFacts = functionFacts(summary, "rax_value_helper");
  bool ok = expect(helperFacts != nullptr, "RAX helper facts missing");
  if (helperFacts != nullptr) {
    const auto *raxFacts = registerFacts(*helperFacts, "RAX");
    ok &= expect(raxFacts != nullptr,
                 "RAX helper RAX facts missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->LiveOut, 64, ~0ULL),
                 "cross-register call_out move did not keep the helper's full "
                 "64-bit RAX live-out");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after cross-register call_out move");
}

// 外部调用后的 ST0.call_out 被 store 到全局内存观察：ExternalReturn["ST0"]
// 与 CallOutObserved[node] 都必须是全 80 位。
bool testX87St0CallOutObservedByStore() {
  llvm::LLVMContext context;
  llvm::Module module("demand-x87-st0-observed", context);
  attachTestAbi(module);
  llvm::Type *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  auto *sink = new llvm::GlobalVariable(
      module, i80, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "st0_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_st0_source",
      module);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "st0_store_root", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", root));
  llvm::Value *pre = loadRegister(builder, st0, "ST0", "ST0.pre", 10);
  builder.CreateCall(external);
  llvm::CallInst *st0CallOut =
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, st0,
          i80, 80, 0, pre, "ST0.call_out");
  builder.CreateStore(st0CallOut, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.IrUnchanged,
                   "demand analysis modified the module for x87 ST0");
  bool sawCallsite = false;
  for (const auto &callsite : summary.Callsites) {
    if (callsite.CalleeName != "external_st0_source") {
      continue;
    }
    sawCallsite = true;
    auto it = callsite.ExternalReturn.find("ST0");
    ok &= expect(it != callsite.ExternalReturn.end() &&
                     it->second.getBitWidth() == 80 && it->second.isAllOnes(),
                 "observed ST0 external return was not full 80 bits");
  }
  ok &= expect(sawCallsite, "external ST0 callsite facts missing");
  auto observedIt = summary.CallOutObserved.find(st0CallOut);
  ok &= expect(observedIt != summary.CallOutObserved.end() &&
                   observedIt->second.getBitWidth() == 80 &&
                   observedIt->second.isAllOnes(),
               "observed ST0 call_out mask was not full 80 bits");
  return ok && verifyOk(module,
                        "module failed verifier after observed ST0 call_out");
}

// ST0.call_out 只被 notdec.x87.push 消费（非语义观察点）：不能把外部函数
// 推成返回 ST0，也不能记录非零的 CallOutObserved。
bool testX87St0CallOutUnobservedByPush() {
  llvm::LLVMContext context;
  llvm::Module module("demand-x87-st0-unobserved", context);
  attachTestAbi(module);
  llvm::Type *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::Type *fp80 = llvm::Type::getX86_FP80Ty(context);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_no_st0_return",
      module);
  llvm::Function *push = notdec::bin2llvm::getOrInsertNativeX87Intrinsic(
      module, "notdec.x87.push", llvm::Type::getVoidTy(context), {fp80},
      false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "st0_push_root", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", root));
  llvm::Value *pre = loadRegister(builder, st0, "ST0", "ST0.pre", 10);
  builder.CreateCall(external);
  llvm::CallInst *st0CallOut =
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, st0,
          i80, 80, 0, pre, "ST0.call_out");
  builder.CreateCall(
      push, {builder.CreateBitCast(st0CallOut, fp80, "ST0.push.value")});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.IrUnchanged,
                   "demand analysis modified the module for x87 ST0 push");
  for (const auto &callsite : summary.Callsites) {
    if (callsite.CalleeName != "external_no_st0_return") {
      continue;
    }
    auto it = callsite.ExternalReturn.find("ST0");
    ok &= expect(it == callsite.ExternalReturn.end() ||
                     it->second.getBitWidth() == 0 || it->second.isZero(),
                 "x87 push-only ST0 call_out was reported as external return");
  }
  auto observedIt = summary.CallOutObserved.find(st0CallOut);
  ok &= expect(observedIt == summary.CallOutObserved.end() ||
                   observedIt->second.getBitWidth() == 0 ||
                   observedIt->second.isZero(),
               "x87 push-only ST0 call_out was reported as observed");
  return ok && verifyOk(module,
                         "module failed verifier after unobserved ST0 call_out");
}

// 改动 1 正例：void 根函数只有高位死读（rawUse 低字节为零）、入口低字节可
// 原样到达出口时，不应注入 ABI 返回活跃性。对应 Os/basenc FUN_371d 形状。
bool testVoidRootWithUpperOnlyRawUseSkipsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-void-root-upper-only-raw-use", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)rax;
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "void_root_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "void_root_upper_only_raw_use", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *take = builder.CreateLoad(
        llvm::Type::getInt1Ty(context), condition, "take");
    builder.CreateCondBr(take, exit, exit);
  }
  llvm::IRBuilder<>(exit).CreateRetVoid();

  overrideRegisterSummaryMasks(*root, "RAX",
                               llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "void_root_upper_only_raw_use");
  bool ok = expect(facts != nullptr, "void root upper-only facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "void root upper-only RAX facts missing");
    ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, 0),
                 "void root with upper-only raw use got ABI return live-out");
  }
  return ok && verifyOk(module,
                        "module failed verifier after void root upper-only");
}

// 改动 1 负例：入口低字节确实被读过时绝不能跳过 ABI 返回活跃性，必须保留
// 完整 LiveOut，即使入口低字节同时可原样到达出口。
bool testRootWithLowByteRawUseAndEntryPathKeepsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-low-byte-raw-use", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "low_raw_use_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_low_byte_raw_use", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *exit = llvm::BasicBlock::Create(context, "exit", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *take = builder.CreateLoad(
        llvm::Type::getInt1Ty(context), condition, "take");
    builder.CreateCondBr(take, exit, exit);
  }
  llvm::IRBuilder<>(exit).CreateRetVoid();

  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0xffULL),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "root_low_byte_raw_use");
  bool ok = expect(facts != nullptr, "low-byte raw-use root facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "low-byte raw-use RAX facts missing");
    ok &= expect(raxFacts != nullptr &&
                     maskEquals(raxFacts->LiveOut, 64, ~0ULL),
                 "root with low-byte raw use lost its full ABI return live-out");
  }
  return ok && verifyOk(module,
                        "module failed verifier after low-byte raw use root");
}

// 改动 2 的 RDX 夹具：根函数 `or eax, edx` 形状，高位经 RDX.entry 的
// `and i32 %entry32, -256` 进入出口 [8:32)，低 8 位本地定值。RDX 是 ABI
// 输入寄存器；正例其入口 [8:32) 仍可能到达出口，负例全写（MayBeEntry=0）。
bool runRootBoolReturnWithRdxUpperEntryCase(llvm::StringRef moduleName,
                                            llvm::StringRef functionName,
                                            bool overwrittenUpper,
                                            bool expectNarrow,
                                            const char *liveMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RDX"});
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *boolSource = new llvm::GlobalVariable(
      module, i8, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "rdx_upper_bool_source");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", root));

  llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx, i64,
      64, 0, nullptr, "RDX.entry");
  llvm::Value *entry32 = builder.CreateTrunc(entry, i32, "RDX.entry.low32");
  llvm::Value *boolByte = builder.CreateLoad(i8, boolSource, "bool.low");
  llvm::Value *boolWide = builder.CreateZExt(boolByte, i32, "bool.low.ext");
  llvm::Value *upperMasked = builder.CreateAnd(
      entry32, llvm::ConstantInt::get(i32, 0xffffff00ULL), "RDX.entry.upper");
  llvm::Value *combined =
      builder.CreateOr(upperMasked, boolWide, "RAX.bool.or");
  llvm::Value *low = builder.CreateTrunc(combined, i8, "RAX.exit.low.value");
  llvm::Value *highShift = builder.CreateLShr(
      combined, llvm::ConstantInt::get(i32, 8), "RAX.exit.high.shift");
  llvm::Value *high = builder.CreateTrunc(highShift, i24, "RAX.exit.high");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i8, 8,
      0, low, "RAX.exit.low");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i24,
      24, 8, high, "RAX.exit.high");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i32,
      32, 32, llvm::ConstantInt::get(i32, 0), "RAX.exit.top");
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(
      *root, "RDX", llvm::APInt(64, 0xffffff00ULL),
      overwrittenUpper ? llvm::APInt(64, 0)
                       : llvm::APInt(64, 0xffffffffffffff00ULL),
      llvm::APInt(64, 0xffULL));
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "RDX upper-entry root facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "RDX upper-entry RAX facts missing");
    uint64_t expectedLiveOut = expectNarrow ? 0xffULL : ~0ULL;
    ok &= expect(
        raxFacts != nullptr &&
            maskEquals(raxFacts->LiveOut, 64, expectedLiveOut),
        liveMessage);
  }
  return ok && verifyOk(module,
                        "module failed verifier after RDX upper-entry root");
}

// 正例：isbase16 的 RDX 形状。RDX 低字节本地定值、高位未初始化入口经
// `or` 带入 RAX[8:32)，LiveOut[RAX] 必须收窄到 i8。
bool testRootBoolReturnWithAbiInputUpperEntryOrShapeNarrowsToI8() {
  return runRootBoolReturnWithRdxUpperEntryCase(
      "demand-root-rdx-upper-or", "root_rdx_upper_or",
      /*overwrittenUpper=*/false, /*expectNarrow=*/true,
      "RDX upper-entry garbage was not narrowed to an i8 RAX return");
}

// 负例：RDX 高位全写（MayBeEntry=0）是真正的已定值返回位，不能收窄。
bool testRootWithOverwrittenAbiInputUpperBitsKeepsFullLiveOut() {
  return runRootBoolReturnWithRdxUpperEntryCase(
      "demand-root-rdx-upper-overwritten", "root_rdx_upper_overwritten",
      /*overwrittenUpper=*/true, /*expectNarrow=*/false,
      "overwritten RDX upper bits incorrectly narrowed RAX live-out");
}

// 改动 2 的 callee 夹具：callee 内 setcc 风格的 scratch 寄存器（R10）
// 低字节本地定值、高位未初始化入口进入 callee 出口 [8:32)；根函数直接
// 返回 callee 的 RAX。正例根函数低字节 = trunc(call_out)；负例根函数把
// call_out 右移 8 位再截低字节，使 callee 高位进入根函数低字节。
bool runRootBoolReturnViaCalleeScratchCase(llvm::StringRef moduleName,
                                           llvm::StringRef functionName,
                                           bool shiftLowFromUpper,
                                           bool expectNarrow,
                                           const char *liveMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *boolSource = new llvm::GlobalVariable(
      module, i8, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "scratch_callee_bool_source");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "scratch_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r10,
        i64, 64, 0, nullptr, "R10.entry");
    llvm::Value *entry32 = builder.CreateTrunc(entry, i32, "R10.entry.low32");
    llvm::Value *boolByte = builder.CreateLoad(i8, boolSource, "bool.low");
    llvm::Value *boolWide = builder.CreateZExt(boolByte, i32, "bool.low.ext");
    llvm::Value *upperMasked = builder.CreateAnd(
        entry32, llvm::ConstantInt::get(i32, 0xffffff00ULL), "R10.entry.upper");
    llvm::Value *combined =
        builder.CreateOr(upperMasked, boolWide, "RAX.callee.bool");
    llvm::Value *low = builder.CreateTrunc(combined, i8, "RAX.exit.low.value");
    llvm::Value *highShift = builder.CreateLShr(
        combined, llvm::ConstantInt::get(i32, 8), "RAX.exit.high.shift");
    llvm::Value *high = builder.CreateTrunc(highShift, i24, "RAX.exit.high");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i8,
        8, 0, low, "RAX.exit.low");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i24,
        24, 8, high, "RAX.exit.high");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i32,
        32, 32, llvm::ConstantInt::get(i32, 0), "RAX.exit.top");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "R10",
                               llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt(64, 0xffffff00ULL),
                               llvm::APInt(64, 0xffULL));
  overrideRegisterSummaryMasks(*callee, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  {
    llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out", 1);
    llvm::Value *lowSource = post;
    llvm::Value *highSource = post;
    if (shiftLowFromUpper) {
      lowSource = builder.CreateLShr(post, llvm::ConstantInt::get(i64, 8),
                                     "RAX.call_out.shifted");
      highSource = lowSource;
    }
    llvm::Value *low = builder.CreateTrunc(lowSource, i8, "RAX.exit.low.value");
    llvm::Value *highShift = builder.CreateLShr(
        highSource, llvm::ConstantInt::get(i64, 8), "RAX.exit.high.shift");
    llvm::Value *high = builder.CreateTrunc(highShift, i24, "RAX.exit.high");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i8,
        8, 0, low, "RAX.exit.low");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i24,
        24, 8, high, "RAX.exit.high");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i32,
        32, 32, llvm::ConstantInt::get(i32, 0), "RAX.exit.top");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "callee scratch root facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "callee scratch root RAX facts missing");
    uint64_t expectedLiveOut = expectNarrow ? 0xffULL : ~0ULL;
    ok &= expect(
        raxFacts != nullptr &&
            maskEquals(raxFacts->LiveOut, 64, expectedLiveOut),
        liveMessage);
    if (expectNarrow) {
      const auto *calleeFacts = functionFacts(summary, "scratch_callee");
      ok &= expect(calleeFacts != nullptr,
                   "callee scratch callee facts missing");
      if (calleeFacts != nullptr) {
        const auto *calleeRaxFacts = registerFacts(*calleeFacts, "RAX");
        ok &= expect(calleeRaxFacts != nullptr &&
                         maskEquals(calleeRaxFacts->LiveOut, 64, 0xffULL),
                     "callee scratch callee RAX LiveOut was not narrowed "
                     "to 0xff");
        const auto *r10Facts = registerFacts(*calleeFacts, "R10");
        ok &= expect(r10Facts != nullptr &&
                         maskEquals(r10Facts->EntryDemanded, 64, 0),
                     "callee scratch callee R10 EntryDemanded was not "
                     "cleared");
      }
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after callee scratch root");
}

// 正例：FUN_66b0 -> FUN_57c0 的 callee R10 形状。根函数出口 [8:32) 严格
// 穿透 call_out 到达 callee 的 R10 未初始化高位入口，低字节与之无关，
// LiveOut[RAX] 必须收窄到 i8。
bool testRootBoolReturnViaCalleeScratchUpperEntryNarrowsToI8() {
  return runRootBoolReturnViaCalleeScratchCase(
      "demand-root-callee-scratch", "root_callee_scratch",
      /*shiftLowFromUpper=*/false, /*expectNarrow=*/true,
      "callee scratch upper garbage was not narrowed to an i8 RAX return");
}

// 负例：根函数 `return callee() >> 8` 把 callee 的上位入口移进低字节，
// 低字节依赖 witness 入口，必须保留完整 LiveOut。
bool testRootShiftingCalleeUpperEntryIntoLowByteKeepsFullLiveOut() {
  return runRootBoolReturnViaCalleeScratchCase(
      "demand-root-callee-scratch-shifted", "root_callee_scratch_shifted",
      /*shiftLowFromUpper=*/true, /*expectNarrow=*/false,
      "shifting callee upper entry into low byte incorrectly narrowed RAX");
}

// 改动 3 的夹具：根函数调用 helper 后写低字节常量并返回，出口 [8:32) 来自
// helper 的 call_out(@RAX) clobber。正例 helper 是已证 void；负例 helper 的
// 低字节退出明确来自真实计算，是非 void callee。
bool runRootBoolReturnWithCalleeClobberCase(llvm::StringRef moduleName,
                                            llvm::StringRef functionName,
                                            bool voidCallee, bool expectNarrow,
                                            const char *liveMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *boolSource = new llvm::GlobalVariable(
      module, i8, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "clobber_bool_source");
  auto *upperSource = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "clobber_upper_source");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *helper = nullptr;
  if (voidCallee) {
    helper = llvm::Function::Create(voidType, llvm::GlobalValue::InternalLinkage,
                                    "void_clobber_helper", module);
    llvm::IRBuilder<>(llvm::BasicBlock::Create(context, "entry", helper))
        .CreateRetVoid();
    overrideRegisterSummaryMasks(*helper, "RAX", llvm::APInt(64, 0),
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt::getAllOnes(64));
  } else {
    helper = llvm::Function::Create(voidType, llvm::GlobalValue::InternalLinkage,
                                    "nonvoid_clobber_helper", module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", helper));
    llvm::Value *lowByte = builder.CreateLoad(i8, boolSource, "helper.low");
    llvm::Value *lowWide = builder.CreateZExt(lowByte, i64, "helper.low.ext");
    llvm::Value *upper32 =
        builder.CreateLoad(i32, upperSource, "helper.upper");
    llvm::Value *upperWide = builder.CreateZExt(upper32, i64, "helper.upper.ext");
    llvm::Value *upperShifted = builder.CreateShl(
        upperWide, llvm::ConstantInt::get(i64, 8), "helper.upper.shifted");
    llvm::Value *combined =
        builder.CreateOr(lowWide, upperShifted, "helper.return");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, combined, "RAX.exit");
    builder.CreateRetVoid();
    overrideRegisterSummaryMasks(*helper, "RAX", llvm::APInt(64, 0xffULL),
                                 llvm::APInt(64, 0),
                                 llvm::APInt::getAllOnes(64));
  }

  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  {
    llvm::IRBuilder<> builder(llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *call = builder.CreateCall(helper);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out", 1);
    llvm::Value *upperMasked = builder.CreateAnd(
        post, llvm::ConstantInt::get(i64, 0xffffffffffffff00ULL),
        "RAX.call_out.upper");
    llvm::Value *combined = builder.CreateOr(
        upperMasked, llvm::ConstantInt::get(i64, 1), "RAX.bool.return");
    llvm::Value *low = builder.CreateTrunc(combined, i8, "RAX.exit.low.value");
    llvm::Value *highShift = builder.CreateLShr(
        combined, llvm::ConstantInt::get(i64, 8), "RAX.exit.high.shift");
    llvm::Value *high = builder.CreateTrunc(highShift, i24, "RAX.exit.high");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i8,
        8, 0, low, "RAX.exit.low");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i24,
        24, 8, high, "RAX.exit.high");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i32,
        32, 32, llvm::ConstantInt::get(i32, 0), "RAX.exit.top");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*root, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "callee clobber root facts missing");
  if (facts != nullptr) {
    const auto *raxFacts = registerFacts(*facts, "RAX");
    ok &= expect(raxFacts != nullptr, "callee clobber root RAX facts missing");
    uint64_t expectedLiveOut = expectNarrow ? 0xffULL : ~0ULL;
    ok &= expect(
        raxFacts != nullptr &&
            maskEquals(raxFacts->LiveOut, 64, expectedLiveOut),
        liveMessage);
    if (voidCallee) {
      const auto *calleeFacts =
          functionFacts(summary, "void_clobber_helper");
      ok &= expect(calleeFacts != nullptr,
                   "void clobber helper facts missing");
      if (calleeFacts != nullptr) {
        const auto *calleeRaxFacts = registerFacts(*calleeFacts, "RAX");
        ok &= expect(calleeRaxFacts != nullptr &&
                         maskEquals(calleeRaxFacts->LiveOut, 64, 0),
                     "void clobber helper RAX LiveOut was not cleared");
      }
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after callee clobber root");
}

// 正例：FUN_6d82 -> FUN_3814 的 void helper clobber 形状。出口 [8:32) 是
// void callee 的 call_out clobber、低字节完全本地定值，LiveOut 必须收窄。
bool testRootBoolReturnWithVoidInternalCalleeUpperClobberNarrowsToI8() {
  return runRootBoolReturnWithCalleeClobberCase(
      "demand-root-void-clobber", "root_void_clobber",
      /*voidCallee=*/true, /*expectNarrow=*/true,
      "void callee upper clobber was not narrowed to an i8 RAX return");
}

// 负例：同形状但 callee 是非 void（低字节来自真实计算），其上位不能当成
// void clobber 垃圾收窄，必须保留完整 LiveOut。
bool testRootReturnWithNonVoidCalleeUpperBitsKeepsFullLiveOut() {
  return runRootBoolReturnWithCalleeClobberCase(
      "demand-root-nonvoid-clobber", "root_nonvoid_clobber",
      /*voidCallee=*/false, /*expectNarrow=*/false,
      "non-void callee upper bits incorrectly narrowed RAX live-out");
}

// 非 ABI 返回寄存器 RSI 的假返回槽拦截：callee 的 RSI 出口值全部只来自
// 早退路径的 Entry(@RSI) 与外部 strcmp 调用后的 CallOut(@RSI)（clobber），
// 没有任何本地定义。caller 观测 call_out(callee, @RSI) 后，processCallOut
// 不得把观察位注入 callee 的 LiveOut，调用点直接落 BoundaryRead。
// locallyDefinedRsi=true 时其中一条路径的出口改为常量本地定义作正例护栏；
// sound=true 时即使形状同负例也不得拦截（carrier-first 语义）。
bool runNonAbiRsiFakeReturnCase(llvm::StringRef moduleName,
                                bool locallyDefinedRsi, bool sound,
                                bool expectIntercepted,
                                const char *liveOutMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "nonabi_rsi_sink");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "nonabi_rsi_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *strcmpDecl = llvm::Function::Create(
      llvm::FunctionType::get(i32, {ptrType, ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "strcmp", module);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "nonabi_rsi_callee",
      module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::BasicBlock *earlyBlock =
      llvm::BasicBlock::Create(context, "early", callee);
  llvm::BasicBlock *clobberBlock =
      llvm::BasicBlock::Create(context, "clobber", callee);
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi, i64,
        64, 0, nullptr, "RSI.entry");
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    builder.CreateCondBr(take, clobberBlock, earlyBlock);

    llvm::IRBuilder<> earlyBuilder(earlyBlock);
    llvm::Value *earlyExitValue =
        locallyDefinedRsi ? llvm::ConstantInt::get(i64, 7) : entryRsi;
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rsi,
        i64, 64, 0, earlyExitValue, "RSI.exit.early");
    earlyBuilder.CreateRetVoid();

    llvm::IRBuilder<> clobberBuilder(clobberBlock);
    llvm::CallInst *strcmpCall = clobberBuilder.CreateCall(
        strcmpDecl,
        {llvm::ConstantPointerNull::get(ptrType),
         llvm::ConstantPointerNull::get(ptrType)});
    notdec::bin2llvm::setNativeRegisterCallsiteId(*strcmpCall, 1);
    llvm::Value *postStrcmp =
        notdec::bin2llvm::createNativeRegisterBoundary(
            clobberBuilder,
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rsi, i64,
            64, 0, llvm::ConstantInt::get(i64, 0), "RSI.call_out.strcmp", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        clobberBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rsi,
        i64, 64, 0, postStrcmp, "RSI.exit.clobber");
    clobberBuilder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "nonabi_rsi_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    llvm::Value *postCallee =
        notdec::bin2llvm::createNativeRegisterBoundary(
            builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rsi,
            i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RSI.call_out.callee",
            1);
    builder.CreateStore(postCallee, sink);
    builder.CreateRetVoid();
  }

  // 外部 strcmp 的 clobber 使 callee 的 RSI 可能被定义、也可能仍是入口值。
  // Tier 2 非 ABI 返回槽要求 callee 对这些位是本地 Must-Def：正例的出口
  // 全部由本地常量或外部 clobber 构成，不再可能保留入口值。
  overrideRegisterSummaryMasks(
      *callee, "RSI", llvm::APInt::getAllOnes(64),
      locallyDefinedRsi ? llvm::APInt(64, 0) : llvm::APInt::getAllOnes(64),
      llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.Sound = sound;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *calleeFacts = functionFacts(summary, "nonabi_rsi_callee");
  const auto *callerFacts = functionFacts(summary, "nonabi_rsi_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "non-ABI RSI fake-return facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *calleeRsi =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "RSI") : nullptr;
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *callerRsi =
      callerFacts != nullptr ? registerFacts(*callerFacts, "RSI") : nullptr;
  ok &= expect(calleeRsi != nullptr && callerRsi != nullptr,
               "non-ABI RSI register facts missing");
  const auto *calleeShape = functionShape(summary, "nonabi_rsi_callee");
  ok &= expect(calleeShape != nullptr, "non-ABI RSI callee shape missing");
  if (expectIntercepted) {
    ok &= expect(calleeRsi != nullptr &&
                     maskEquals(calleeRsi->LiveOut, 64, 0),
                 liveOutMessage);
    ok &= expect(calleeShape != nullptr &&
                     calleeShape->ReturnWidths.count("RSI") == 0,
                 "fake RSI return slot survived in callee shape");
    ok &= expect(callerRsi != nullptr && !callerRsi->BoundaryRead.isZero(),
                 "intercepted RSI observation did not become a caller "
                 "boundary read");
  } else {
    ok &= expect(calleeRsi != nullptr && !calleeRsi->LiveOut.isZero(),
                 liveOutMessage);
    if (locallyDefinedRsi) {
      ok &= expect(calleeShape != nullptr &&
                       calleeShape->ReturnWidths.count("RSI") != 0,
                   "locally defined RSI lost its return slot");
    }
    if (sound) {
      ok &= expect(callerRsi != nullptr && callerRsi->BoundaryRead.isZero(),
                   "sound mode turned the RSI call_out observation into a "
                   "caller boundary read");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after non-ABI RSI test");
}

// 负例（拦截）：RSI 出口只有 Entry 与外部 strcmp 的 CallOut clobber，
// callee 的 LiveOut(RSI) 必须为 0、返回槽不含 RSI，caller 落边界读。
bool testNonAbiRsiClobberAndEntryExitDoesNotCreateFakeReturn() {
  return runNonAbiRsiFakeReturnCase(
      "demand-nonabi-rsi-fake-return", /*locallyDefinedRsi=*/false,
      /*sound=*/false, /*expectIntercepted=*/true,
      "non-ABI RSI clobber/entry exit was injected into callee LiveOut");
}

// 正例（护栏）：callee 在至少一条路径上本地定义 RSI 到达 exit(@RSI)，
// 必须保留 LiveOut 与 RSI 返回槽。
bool testNonAbiRsiLocallyDefinedExitKeepsReturnSlot() {
  return runNonAbiRsiFakeReturnCase(
      "demand-nonabi-rsi-local-define", /*locallyDefinedRsi=*/true,
      /*sound=*/false, /*expectIntercepted=*/false,
      "locally defined RSI exit lost its callee LiveOut");
}

// Sound 模式护栏：与负例同构，但 Sound=true 时不拦截，LiveOut 保留。
bool testNonAbiRsiFakeReturnNotInterceptedInSoundMode() {
  return runNonAbiRsiFakeReturnCase(
      "demand-nonabi-rsi-fake-return-sound", /*locallyDefinedRsi=*/false,
      /*sound=*/true, /*expectIntercepted=*/false,
      "sound mode lost the RSI LiveOut for the fake-return shape");
}

// 导出 wrapper（External 约定函数）调用内部 inner，inner 本地定义并返回
// R10；根调用者调用 wrapper 后观察 call_out(@R10)。Phase 3 的 shape 只允许
// External 函数用 ABI 输出/InternalReturnRegisters 作返回槽，因此 Phase 2
// 不得把调用点观察位注入 wrapper 的 LiveOut，否则会沿 wrapper 的 Exit
// anchor 反向给 inner 长出 R10 返回槽。
bool runExportedWrapperNonAbiReturnCase(llvm::StringRef moduleName,
                                        bool pinNonAbiReturn,
                                        bool expectIntercepted) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName.str(), context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "nonabi_return_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *inner = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "nonabi_return_inner",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", inner));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r10, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "R10.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *wrapper = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "nonabi_return_wrapper",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapper));
    llvm::CallInst *innerCall = builder.CreateCall(inner);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*innerCall, 1);
    llvm::Value *postInnerR10 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r10,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "R10.call_out.inner", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r10, i64,
        64, 0, postInnerR10, "R10.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 11), "RAX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "nonabi_return_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *wrapperCall = builder.CreateCall(wrapper);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*wrapperCall, 1);
    llvm::Value *observedR10 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r10,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "R10.call_out.wrapper", 1);
    builder.CreateStore(observedR10, sink);
    llvm::Value *observedRax = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.wrapper", 1);
    builder.CreateStore(observedRax, sink);
    builder.CreateRetVoid();
  }

  overrideRegisterSummaryMasks(*inner, "R10", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));
  overrideRegisterSummaryMasks(*wrapper, "R10", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));
  overrideRegisterSummaryMasks(*wrapper, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  if (pinNonAbiReturn) {
    notdec::bin2llvm::NativeSignaturePin pin;
    pin.Returns.emplace();
    pin.Returns->push_back(
        notdec::bin2llvm::NativeRegisterSlotSpec{"R10", 64});
    options.PinnedSignatures["nonabi_return_wrapper"] = pin;
  }
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *wrapperFacts = functionFacts(summary, "nonabi_return_wrapper");
  const auto *innerFacts = functionFacts(summary, "nonabi_return_inner");
  const auto *callerFacts = functionFacts(summary, "nonabi_return_caller");
  bool ok = true;
  ok &= expect(wrapperFacts != nullptr, "exported wrapper facts missing");
  ok &= expect(innerFacts != nullptr, "internal inner facts missing");
  ok &= expect(callerFacts != nullptr, "return boundary caller facts missing");
  const auto *wrapperR10Facts =
      wrapperFacts != nullptr ? registerFacts(*wrapperFacts, "R10") : nullptr;
  const auto *wrapperRaxFacts =
      wrapperFacts != nullptr ? registerFacts(*wrapperFacts, "RAX") : nullptr;
  const auto *innerR10Facts =
      innerFacts != nullptr ? registerFacts(*innerFacts, "R10") : nullptr;
  const auto *callerR10Facts =
      callerFacts != nullptr ? registerFacts(*callerFacts, "R10") : nullptr;
  ok &= expect(wrapperR10Facts != nullptr && wrapperRaxFacts != nullptr &&
                   innerR10Facts != nullptr && callerR10Facts != nullptr,
               "non-ABI return register facts missing");
  const notdec::bin2llvm::NativeRegisterDemandShapeFacts *wrapperShape =
      functionShape(summary, "ext:nonabi_return_wrapper");
  const notdec::bin2llvm::NativeRegisterDemandShapeFacts *innerShape =
      functionShape(summary, "nonabi_return_inner");
  ok &= expect(wrapperShape != nullptr && innerShape != nullptr,
               "non-ABI return shapes missing");
  if (expectIntercepted) {
    ok &= expect(wrapperR10Facts != nullptr &&
                     maskEquals(wrapperR10Facts->LiveOut, 64, 0),
                 "exported wrapper non-ABI R10 call-out entered LiveOut");
    ok &= expect(callerR10Facts != nullptr &&
                     maskEquals(callerR10Facts->BoundaryRead, 64, ~0ULL),
                 "intercepted wrapper R10 observation did not become a "
                 "caller boundary read");
    ok &= expect(innerR10Facts != nullptr &&
                     maskEquals(innerR10Facts->LiveOut, 64, 0),
                 "exported wrapper leaked non-ABI R10 LiveOut into inner");
    ok &= expect(innerShape != nullptr &&
                     innerShape->ReturnWidths.count("R10") == 0,
                 "internal inner grew a dead R10 return field");
    ok &= expect(wrapperShape != nullptr &&
                     wrapperShape->ReturnWidths.count("R10") == 0 &&
                     wrapperShape->ReturnWidths.count("RAX") != 0,
                 "exported wrapper shape is not ABI-only (RAX)");
    ok &= expect(wrapperRaxFacts != nullptr &&
                     !wrapperRaxFacts->LiveOut.isZero(),
                 "ABI RAX return was dropped from exported wrapper LiveOut");
  } else {
    ok &= expect(wrapperR10Facts != nullptr &&
                     !wrapperR10Facts->LiveOut.isZero(),
                 "pinned external non-ABI R10 LiveOut was not honored");
    ok &= expect(callerR10Facts != nullptr &&
                     callerR10Facts->BoundaryRead.isZero(),
                 "pinned external R10 observation was turned into boundary read");
    // Phase 2 的 summary.Shapes 在 External 约定下先按 ABI 过滤，pinned
    // 槽在 Phase 3 的 applyForcedAbiAndPinnedShapes 中精确覆写 shape；用
    // 完整 rewrite 验证 pinned 的 R10 返回槽仍被保留。
    notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
    rewriteOptions.PinnedSignatures = options.PinnedSignatures;
    notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                        rewriteOptions);
    llvm::Function *rewrittenWrapper =
        module.getFunction("nonabi_return_wrapper");
    ok &= expect(rewrittenWrapper != nullptr &&
                     rewrittenWrapper->getReturnType()->isIntegerTy(64) &&
                     rewrittenWrapper->arg_size() == 0,
                 "pinned external non-ABI R10 return slot was dropped from "
                 "the rewritten interface shape");
  }
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after non-ABI return boundary test");
}

// 核心回归：External 约定 wrapper 的非 ABI 返回观察不得注入 wrapper LiveOut，
// 不得经 Exit anchor 反向给内部 callee 长出 R10 死返回字段。
bool testExternalCalleeNonAbiReturnBecomesBoundaryRead() {
  return runExportedWrapperNonAbiReturnCase(
      "demand-external-nonabi-return-boundary",
      /*pinNonAbiReturn=*/false, /*expectIntercepted=*/true);
}

// 正例护栏：Internal callee 的真实 caller-saved 返回通道不受新边界检查
// 影响，R10 仍进入 LiveOut 与 shape.Returns。
bool testInternalCalleeNonAbiReturnStillAllowed() {
  llvm::LLVMContext context;
  llvm::Module module("demand-internal-nonabi-return-allowed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "internal_return_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "internal_r10_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r10, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "R10.exit");
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "internal_r10_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    llvm::Value *observedR10 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r10,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "R10.call_out.callee", 1);
    builder.CreateStore(observedR10, sink);
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "R10", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  const auto *calleeFacts = functionFacts(summary, "internal_r10_callee");
  const auto *callerFacts = functionFacts(summary, "internal_r10_caller");
  ok &= expect(calleeFacts != nullptr && callerFacts != nullptr,
               "internal non-ABI return facts missing");
  const auto *calleeR10 =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "R10") : nullptr;
  const auto *callerR10 =
      callerFacts != nullptr ? registerFacts(*callerFacts, "R10") : nullptr;
  ok &= expect(calleeR10 != nullptr && !calleeR10->LiveOut.isZero(),
               "internal caller-saved R10 return lost its LiveOut");
  const auto *calleeShape = functionShape(summary, "internal_r10_callee");
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ReturnWidths.count("R10") != 0,
               "internal caller-saved R10 return lost its shape slot");
  ok &= expect(callerR10 != nullptr && callerR10->BoundaryRead.isZero(),
               "internal R10 return observation became a boundary read");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after internal non-ABI return test");
}

// 回归：用户 pinned 的 External 非 ABI 返回槽必须继续生效，不落边界读。
bool testPinnedExternalNonAbiReturnStillHonored() {
  return runExportedWrapperNonAbiReturnCase(
      "demand-pinned-external-nonabi-return",
      /*pinNonAbiReturn=*/true, /*expectIntercepted=*/false);
}

// 回归：External ABI 输出（RAX/RDX）仍正常注入 LiveOut 并进入返回 shape，
// 不被新边界检查误杀。
bool testExternalAbiOutputReturnStillPropagates() {
  llvm::LLVMContext context;
  llvm::Module module("demand-external-abi-output-return", context);
  module.setDataLayout("e-p:64:64");
  attachMultiOutputTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "abi_output_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "abi_output_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", external));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 11), "RAX.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx, i64,
        64, 0, llvm::ConstantInt::get(i64, 13), "RDX.exit");
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "abi_output_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *externalCall = builder.CreateCall(external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*externalCall, 1);
    for (auto &[global, name] :
         std::vector<std::pair<llvm::GlobalVariable *, const char *>>{
             {rax, "RAX"}, {rdx, "RDX"}}) {
      llvm::Value *observed = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut,
          global, i64, 64, 0, llvm::ConstantInt::get(i64, 0),
          (std::string(name) + ".call_out.callee").c_str(), 1);
      builder.CreateStore(observed, sink);
    }
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*external, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));
  overrideRegisterSummaryMasks(*external, "RDX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));
  // caller 是无调用者的根函数；把自身 primary ABI 输出标成未定义，避免
  // initializeAbiReturnLive 的根返回种子在 BoundaryRead 里制造无关噪声。
  overrideRegisterSummaryMasks(*caller, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  const auto *externalFacts = functionFacts(summary, "abi_output_callee");
  const auto *callerFacts = functionFacts(summary, "abi_output_caller");
  ok &= expect(externalFacts != nullptr && callerFacts != nullptr,
               "external ABI output facts missing");
  const auto *raxFacts =
      externalFacts != nullptr ? registerFacts(*externalFacts, "RAX") : nullptr;
  const auto *rdxFacts =
      externalFacts != nullptr ? registerFacts(*externalFacts, "RDX") : nullptr;
  ok &= expect(raxFacts != nullptr && !raxFacts->LiveOut.isZero(),
               "external ABI RAX return lost LiveOut");
  ok &= expect(rdxFacts != nullptr && !rdxFacts->LiveOut.isZero(),
               "external ABI RDX return lost LiveOut");
  const auto *externalShape = functionShape(summary, "ext:abi_output_callee");
  ok &= expect(externalShape != nullptr &&
                   externalShape->ReturnWidths.count("RAX") != 0 &&
                   externalShape->ReturnWidths.count("RDX") != 0,
               "external ABI output shape missing RAX/RDX returns");
  for (const char *name : {"RAX", "RDX"}) {
    const auto *callerFactsForReg =
        callerFacts != nullptr ? registerFacts(*callerFacts, name) : nullptr;
    ok &= expect(callerFactsForReg != nullptr &&
                     callerFactsForReg->BoundaryRead.isZero(),
                 "external ABI output return turned into a boundary read");
  }
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after external ABI output test");
}

// EntryStackPointer 负偏移保存已证保留 callee-saved R12 的正/负例公共
// 构造：store hoist 到 %RSP.entry + offset。若 slot 严格在入口 RSP 以下、
// 无地址逃逸且 R12 已证保留（MayBeDefined=0、MayUseEntry=0），该死保存
// 不得进入 EntryObserved/EntryDemanded；任一条件不满足都必须仍被观察。
bool runEntryStackR12Case(llvm::StringRef moduleName, int64_t slotOffset,
                          bool escapeToCall, bool mayBeDefined,
                          bool expectSkipped) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false),
      llvm::GlobalValue::ExternalLinkage, "entry_stack_escape_sink", module);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "entry_stack_r12_save",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryR12 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12, i64,
      64, 0, nullptr, "R12.entry");
  llvm::Value *rspEntry = builder.CreateLoad(i64, rsp, "rsp.entry.load");
  llvm::Value *slotAddress = builder.CreateAdd(
      rspEntry, llvm::ConstantInt::get(i64, slotOffset), "r12.slot.addr");
  llvm::Value *slotPointer =
      builder.CreateIntToPtr(slotAddress, ptrType, "r12.slot.ptr");
  builder.CreateStore(entryR12, slotPointer);
  if (escapeToCall) {
    builder.CreateCall(escapeSink, {slotPointer});
  }
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(
      *function, "R12", llvm::APInt(64, 0), llvm::APInt::getAllOnes(64),
      mayBeDefined ? llvm::APInt::getAllOnes(64) : llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "entry_stack_r12_save");
  bool ok = expect(facts != nullptr, "entry-stack R12 function facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *r12Facts =
      facts != nullptr ? registerFacts(*facts, "R12") : nullptr;
  ok &= expect(r12Facts != nullptr, "entry-stack R12 register facts missing");
  if (expectSkipped) {
    ok &= expect(r12Facts != nullptr &&
                     maskEquals(r12Facts->EntryObserved, 64, 0),
                 "proven preserved R12 save below entry RSP was observed");
    ok &= expect(r12Facts != nullptr &&
                     maskEquals(r12Facts->EntryDemanded, 64, 0),
                 "proven preserved R12 save below entry RSP was demanded");
  } else {
    ok &= expect(r12Facts != nullptr &&
                     maskEquals(r12Facts->EntryObserved, 64, ~0ULL),
                 "unproven R12 entry-stack save lost its entry observation");
  }
  return ok && verifyOk(module,
                        "module failed verifier after entry-stack R12 test");
}

// 正例：EntryStackPointer -16 保存已证保留 R12，跳过该 store。
bool testEntryStackNegativeSlotSkipsProvenR12Save() {
  return runEntryStackR12Case("demand-entry-stack-r12-positive", -16,
                              /*escapeToCall=*/false,
                              /*mayBeDefined=*/false, /*expectSkipped=*/true);
}

// 负例：同一负偏移地址逃逸给外部调用，不得跳过。
bool testEntryStackNegativeSlotEscapeKeepsR12Save() {
  return runEntryStackR12Case("demand-entry-stack-r12-escape", -16,
                              /*escapeToCall=*/true,
                              /*mayBeDefined=*/false, /*expectSkipped=*/false);
}

// 负例：偏移 >= 0（入口栈实参区），不得按死保存跳过。
bool testEntryStackNonNegativeSlotKeepsR12Save() {
  return runEntryStackR12Case("demand-entry-stack-r12-nonnegative", 8,
                              /*escapeToCall=*/false,
                              /*mayBeDefined=*/false, /*expectSkipped=*/false);
}

// 负例：R12 MayBeDefined != 0（未证保留），不得跳过。
bool testEntryStackDefinedR12SaveIsKept() {
  return runEntryStackR12Case("demand-entry-stack-r12-defined", -16,
                              /*escapeToCall=*/false,
                              /*mayBeDefined=*/true, /*expectSkipped=*/false);
}

// 配对 PHI 守卫用例：header 块同块 i1 条件 PHI 与 i64 值 PHI 配对，
// 一条入边来自已定义常量 9，另一条来自 @RSI 入口读；store 只在
// %cond == false 的出边后执行。nonConstantCond 时另一条条件入边为
// 函数 i1 形参（非常量），不得剪枝。
bool runPhiGuardCase(const char *moduleName, const char *functionName,
                     bool nonConstantCond, uint64_t expectedMask) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i1}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *predDefined =
      llvm::BasicBlock::Create(context, "pred_defined", function);
  llvm::BasicBlock *predEntry =
      llvm::BasicBlock::Create(context, "pred_entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *storeBlock =
      llvm::BasicBlock::Create(context, "store_bb", function);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip_bb", function);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(function->getArg(0), predEntry, predDefined);

  llvm::IRBuilder<> definedBuilder(predDefined);
  definedBuilder.CreateBr(header);

  llvm::IRBuilder<> entryReadBuilder(predEntry);
  llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
      entryReadBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
      rsi, i64, 64, 0, nullptr, "RSI.entry");
  entryReadBuilder.CreateBr(header);

  llvm::IRBuilder<> headerBuilder(header);
  llvm::PHINode *condPhi =
      headerBuilder.CreatePHI(i1, 2, "cond");
  llvm::PHINode *valuePhi =
      headerBuilder.CreatePHI(i64, 2, "val");
  condPhi->addIncoming(llvm::ConstantInt::getFalse(context), predDefined);
  condPhi->addIncoming(nonConstantCond
                           ? static_cast<llvm::Value *>(function->getArg(0))
                           : static_cast<llvm::Value *>(
                                 llvm::ConstantInt::getTrue(context)),
                       predEntry);
  valuePhi->addIncoming(llvm::ConstantInt::get(i64, 9), predDefined);
  valuePhi->addIncoming(entryRsi, predEntry);
  headerBuilder.CreateCondBr(condPhi, skipBlock, storeBlock);

  llvm::IRBuilder<> storeBuilder(storeBlock);
  storeBuilder.CreateStore(valuePhi, sink);
  storeBuilder.CreateRetVoid();

  llvm::IRBuilder<> skipBuilder(skipBlock);
  skipBuilder.CreateRetVoid();

  // 手工构造 post-SSA 形态（LocalSSA 的 CFG 化简会消除配对 PHI）：直接
  // 声明 RSI 的 Phase 1 结构效应为入口全宽向上使用、无本地定义。
  overrideRegisterSummaryMasks(*function, "RSI",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "phi-guard function facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *rsiFacts =
      facts != nullptr ? registerFacts(*facts, "RSI") : nullptr;
  ok &= expect(rsiFacts != nullptr, "phi-guard RSI register facts missing");
  ok &= expect(rsiFacts != nullptr &&
                   maskEquals(rsiFacts->EntryDemanded, 64, expectedMask),
               "phi-guard RSI EntryDemanded mismatch");
  ok &= expect(rsiFacts != nullptr &&
                   maskEquals(rsiFacts->EntryObserved, 64, expectedMask),
               "phi-guard RSI EntryObserved mismatch");
  return ok && verifyOk(module,
                        "module failed verifier after phi-guard test");
}

// 正例：store 只观察已定义入边（常量 9），入口 RSI 入边被守卫剪枝，
// RSI 的 EntryDemanded/EntryObserved 均为 0。
bool testPhiGuardStoreOnlyObservesDefinedIncoming() {
  return runPhiGuardCase("demand-phi-guard-positive", "phi_guard_pos",
                         /*nonConstantCond=*/false, /*expectedMask=*/0);
}

// 负例：条件入边非常量，不得剪枝，入口 RSI 必须保守保留（全宽）。
bool testPhiGuardNonConstantConditionKeepsEntryRsi() {
  return runPhiGuardCase("demand-phi-guard-negative", "phi_guard_neg",
                         /*nonConstantCond=*/true,
                         /*expectedMask=*/~0ULL);
}

// truncate 形态配对 PHI 守卫用例：
// mode 0 = 正例（icmp eq i8 %flagPhi, 0 + 同步自环循环头 PHI，下游汇合
//   PHI 一条入边直接守卫、一条入边被守卫出边支配）；
// mode 1 = 负例（valuePhi 自环但 flagPhi 在回边被改写为 1，非同步自环）；
// mode 2 = 负例（入口前驱终结符为 switch，0/1 两个 case 同指 header，
//   不得把 flag 入边误推导为单个常量）；
// mode 3 = 负例（下游守卫方向相反，入口边 flag==0 正是允许到达者）。
bool runTruncatePhiGuardCase(const char *moduleName, const char *functionName,
                             int mode, uint64_t expectedMask) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i1, i8}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, functionName, module);
  llvm::Value *dispatchArg = function->getArg(0);
  llvm::Value *flagInput = function->getArg(1);

  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *predDefined =
      llvm::BasicBlock::Create(context, "pred_defined", function);
  llvm::BasicBlock *predEntry =
      llvm::BasicBlock::Create(context, "pred_entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *loopBB =
      llvm::BasicBlock::Create(context, "loop_body", function);
  llvm::BasicBlock *backBB =
      llvm::BasicBlock::Create(context, "back_edge", function);
  llvm::BasicBlock *dispatchBB =
      llvm::BasicBlock::Create(context, "dispatch", function);
  llvm::BasicBlock *check1BB =
      llvm::BasicBlock::Create(context, "check_direct", function);
  llvm::BasicBlock *check2BB =
      llvm::BasicBlock::Create(context, "check_dominating", function);
  llvm::BasicBlock *pred2BB =
      llvm::BasicBlock::Create(context, "pred_merge2", function);
  llvm::BasicBlock *mergeBB =
      llvm::BasicBlock::Create(context, "merge", function);
  llvm::BasicBlock *exitBB =
      llvm::BasicBlock::Create(context, "exit_bb", function);

  llvm::IRBuilder<> entryBuilder(entry);
  if (mode == 2) {
    entryBuilder.CreateBr(predEntry);
  } else {
    entryBuilder.CreateCondBr(dispatchArg, predEntry, predDefined);
  }

  llvm::IRBuilder<> definedBuilder(predDefined);
  definedBuilder.CreateBr(header);

  llvm::IRBuilder<> entryReadBuilder(predEntry);
  llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
      entryReadBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
      rsi, i64, 64, 0, nullptr, "RSI.entry");
  if (mode == 2) {
    llvm::SwitchInst *switchInst =
        entryReadBuilder.CreateSwitch(flagInput, predDefined);
    switchInst->addCase(
        llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(i8, 0)), header);
    switchInst->addCase(
        llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(i8, 1)), header);
  } else {
    entryReadBuilder.CreateBr(header);
  }

  llvm::IRBuilder<> headerBuilder(header);
  // mode 2 的 switch 有两个 case 同指 header，前驱迭代会给出两条边，
  // PHI 必须各有两条 predEntry 入边，与单个 case 的情形区分开。
  unsigned headerIncomingCount = mode == 2 ? 4 : 3;
  llvm::PHINode *flagPhi =
      headerBuilder.CreatePHI(i8, headerIncomingCount, "flag");
  llvm::PHINode *valuePhi =
      headerBuilder.CreatePHI(i64, headerIncomingCount, "value");
  llvm::Value *flagEntryIncoming =
      mode == 2 ? flagInput
                : static_cast<llvm::Value *>(
                      llvm::ConstantInt::get(i8, 0));
  flagPhi->addIncoming(flagEntryIncoming, predEntry);
  if (mode == 2) {
    flagPhi->addIncoming(flagEntryIncoming, predEntry);
  }
  flagPhi->addIncoming(llvm::ConstantInt::get(i8, 1), predDefined);
  flagPhi->addIncoming(mode == 1
                           ? static_cast<llvm::Value *>(
                                 llvm::ConstantInt::get(i8, 1))
                           : static_cast<llvm::Value *>(flagPhi),
                       backBB);
  valuePhi->addIncoming(entryRsi, predEntry);
  if (mode == 2) {
    valuePhi->addIncoming(entryRsi, predEntry);
  }
  valuePhi->addIncoming(llvm::ConstantInt::get(i64, 9), predDefined);
  valuePhi->addIncoming(valuePhi, backBB);
  headerBuilder.CreateBr(loopBB);

  llvm::IRBuilder<> loopBuilder(loopBB);
  loopBuilder.CreateCondBr(dispatchArg, backBB, dispatchBB);

  llvm::IRBuilder<> backBuilder(backBB);
  backBuilder.CreateBr(header);

  llvm::IRBuilder<> dispatchBuilder(dispatchBB);
  dispatchBuilder.CreateCondBr(dispatchArg, check2BB, check1BB);

  auto addCheck = [&](llvm::BasicBlock *block, llvm::BasicBlock *through) {
    llvm::IRBuilder<> builder(block);
    llvm::Value *cmp = builder.CreateICmpEQ(
        flagPhi, llvm::ConstantInt::get(i8, 0), "flag_is_zero");
    if (mode == 3) {
      builder.CreateCondBr(cmp, through, exitBB);
    } else {
      builder.CreateCondBr(cmp, exitBB, through);
    }
  };
  addCheck(check1BB, mergeBB);
  addCheck(check2BB, pred2BB);

  llvm::IRBuilder<> pred2Builder(pred2BB);
  pred2Builder.CreateBr(mergeBB);

  llvm::IRBuilder<> exitBuilder(exitBB);
  exitBuilder.CreateRetVoid();

  llvm::IRBuilder<> mergeBuilder(mergeBB);
  llvm::PHINode *downPhi = mergeBuilder.CreatePHI(i64, 2, "down");
  downPhi->addIncoming(valuePhi, check1BB);
  downPhi->addIncoming(valuePhi, pred2BB);
  mergeBuilder.CreateStore(downPhi, sink);
  mergeBuilder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "RSI",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "truncate phi-guard facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *rsiFacts =
      facts != nullptr ? registerFacts(*facts, "RSI") : nullptr;
  ok &= expect(rsiFacts != nullptr, "truncate phi-guard RSI facts missing");
  ok &= expect(rsiFacts != nullptr &&
                   maskEquals(rsiFacts->EntryDemanded, 64, expectedMask),
               "truncate phi-guard RSI EntryDemanded mismatch");
  ok &= expect(rsiFacts != nullptr &&
                   maskEquals(rsiFacts->EntryObserved, 64, expectedMask),
               "truncate phi-guard RSI EntryObserved mismatch");
  return ok && verifyOk(module,
                        "module failed verifier after truncate phi-guard test");
}

// 正例 1（truncate 模式）：同步自环 + 下游直接/支配守卫，入口边被剪掉。
bool testPhiGuardIcmpSyncLoopPrunesEntryRsi() {
  return runTruncatePhiGuardCase("demand-phi-guard-truncate-pos",
                                 "phi_guard_truncate_pos", 0, 0);
}

// 负例 1：非同步自环（flagPhi 回边被改写为 1），必须保守保留入口。
bool testPhiGuardNonSyncSelfLoopKeepsEntryRsi() {
  return runTruncatePhiGuardCase("demand-phi-guard-truncate-nonsync",
                                 "phi_guard_truncate_nonsync", 1, ~0ULL);
}

// 负例 2：switch 两个 case 同指 header，不得误推导常量，保守保留入口。
bool testPhiGuardSwitchTwoCasesKeepsEntryRsi() {
  return runTruncatePhiGuardCase("demand-phi-guard-truncate-switch",
                                 "phi_guard_truncate_switch", 2, ~0ULL);
}

// 负例 3：守卫方向相反（flag==0 的入口边允许到达使用点），保守保留入口。
bool testPhiGuardOppositeDirectionKeepsEntryRsi() {
  return runTruncatePhiGuardCase("demand-phi-guard-truncate-opposite",
                                 "phi_guard_truncate_opposite", 3, ~0ULL);
}

// 正例 2（pr 模式）：i8/i24 子区间 PHI 经 zext/shl/or 位拼装，icmp eq
// i32 <assembled>, 10 的 false 出边支配使用点；入口携带边分别由常量、
// 前驱 i8 icmp eq 终结符、前驱整式 i32 icmp eq 终结符证明与守卫矛盾。
bool testPhiGuardBitAssemblyPrPrunesEntryRsi() {
  llvm::LLVMContext context;
  llvm::Module module("demand-phi-guard-pr-pos", context);
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i24 = llvm::Type::getIntNTy(context, 24);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i1, i8, i8, i24}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_guard_pr_pos", module);
  llvm::Value *dispatchArg = function->getArg(0);
  llvm::Value *v8 = function->getArg(1);
  llvm::Value *vLo = function->getArg(2);
  llvm::Value *vHi = function->getArg(3);

  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *dispA =
      llvm::BasicBlock::Create(context, "disp_a", function);
  llvm::BasicBlock *dispB =
      llvm::BasicBlock::Create(context, "disp_b", function);
  llvm::BasicBlock *pConst =
      llvm::BasicBlock::Create(context, "pred_const", function);
  llvm::BasicBlock *pEq8 =
      llvm::BasicBlock::Create(context, "pred_eq8", function);
  llvm::BasicBlock *pEq32 =
      llvm::BasicBlock::Create(context, "pred_eq32", function);
  llvm::BasicBlock *pDefined =
      llvm::BasicBlock::Create(context, "pred_defined", function);
  llvm::BasicBlock *joinBB =
      llvm::BasicBlock::Create(context, "join", function);
  llvm::BasicBlock *guardBB =
      llvm::BasicBlock::Create(context, "guard_bb", function);
  llvm::BasicBlock *useBB =
      llvm::BasicBlock::Create(context, "use_bb", function);
  llvm::BasicBlock *exitBB =
      llvm::BasicBlock::Create(context, "exit_bb", function);
  llvm::BasicBlock *doneBB =
      llvm::BasicBlock::Create(context, "done_bb", function);

  auto makeAssembly = [](llvm::IRBuilder<> &builder, llvm::Value *lo,
                         llvm::Value *hi) {
    llvm::Value *hiExt = builder.CreateZExt(hi, builder.getInt32Ty(), "hi_ext");
    llvm::Value *hiShift = builder.CreateShl(
        hiExt, llvm::ConstantInt::get(builder.getInt32Ty(), 8), "hi_shift");
    llvm::Value *loExt = builder.CreateZExt(lo, builder.getInt32Ty(), "lo_ext");
    return builder.CreateOr(hiShift, loExt, "assembled");
  };

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
      entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
      i64, 64, 0, nullptr, "RSI.entry");
  llvm::Value *entryPart =
      entryBuilder.CreateTrunc(entryRsi, i32, "entry_part");
  entryBuilder.CreateCondBr(dispatchArg, pConst, dispA);

  llvm::IRBuilder<> dispABuilder(dispA);
  dispABuilder.CreateCondBr(dispatchArg, pEq8, dispB);

  llvm::IRBuilder<> dispBBuilder(dispB);
  dispBBuilder.CreateCondBr(dispatchArg, pEq32, pDefined);

  llvm::IRBuilder<> constBuilder(pConst);
  constBuilder.CreateBr(joinBB);

  llvm::IRBuilder<> eq8Builder(pEq8);
  llvm::Value *cmpEq8 = eq8Builder.CreateICmpEQ(
      v8, llvm::ConstantInt::get(i8, 10), "pred_eq8_cmp");
  eq8Builder.CreateCondBr(cmpEq8, joinBB, exitBB);

  llvm::IRBuilder<> eq32Builder(pEq32);
  llvm::Value *predAssembled = makeAssembly(eq32Builder, vLo, vHi);
  llvm::Value *cmpEq32 = eq32Builder.CreateICmpEQ(
      predAssembled, llvm::ConstantInt::get(i32, 10), "pred_eq32_cmp");
  eq32Builder.CreateCondBr(cmpEq32, joinBB, exitBB);

  llvm::IRBuilder<> definedBuilder(pDefined);
  definedBuilder.CreateBr(joinBB);

  llvm::IRBuilder<> joinBuilder(joinBB);
  llvm::PHINode *loPhi = joinBuilder.CreatePHI(i8, 4, "lo");
  llvm::PHINode *hiPhi = joinBuilder.CreatePHI(i24, 4, "hi");
  llvm::PHINode *valPhi = joinBuilder.CreatePHI(i32, 4, "val");
  loPhi->addIncoming(llvm::ConstantInt::get(i8, 10), pConst);
  loPhi->addIncoming(v8, pEq8);
  loPhi->addIncoming(vLo, pEq32);
  loPhi->addIncoming(llvm::ConstantInt::get(i8, 7), pDefined);
  hiPhi->addIncoming(llvm::ConstantInt::get(i24, 0), pConst);
  hiPhi->addIncoming(llvm::ConstantInt::get(i24, 0), pEq8);
  hiPhi->addIncoming(vHi, pEq32);
  hiPhi->addIncoming(llvm::ConstantInt::get(i24, 0), pDefined);
  valPhi->addIncoming(entryPart, pConst);
  valPhi->addIncoming(entryPart, pEq8);
  valPhi->addIncoming(entryPart, pEq32);
  valPhi->addIncoming(llvm::ConstantInt::get(i32, 42), pDefined);
  joinBuilder.CreateBr(guardBB);

  llvm::IRBuilder<> guardBuilder(guardBB);
  llvm::Value *assembled = makeAssembly(guardBuilder, loPhi, hiPhi);
  llvm::Value *cmpUse = guardBuilder.CreateICmpEQ(
      assembled, llvm::ConstantInt::get(i32, 10), "guard_cmp");
  guardBuilder.CreateCondBr(cmpUse, exitBB, useBB);

  llvm::IRBuilder<> useBuilder(useBB);
  llvm::Value *ext = useBuilder.CreateZExt(valPhi, i64, "ext");
  llvm::Value *cmpDirect = useBuilder.CreateICmpEQ(
      valPhi, llvm::ConstantInt::get(i32, 123), "val_cmp");
  useBuilder.CreateStore(ext, sink);
  useBuilder.CreateCondBr(cmpDirect, exitBB, doneBB);

  llvm::IRBuilder<> exitBuilder(exitBB);
  exitBuilder.CreateRetVoid();

  llvm::IRBuilder<> doneBuilder(doneBB);
  doneBuilder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "RSI",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "phi_guard_pr_pos");
  bool ok = expect(facts != nullptr, "pr phi-guard function facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *rsiFacts =
      facts != nullptr ? registerFacts(*facts, "RSI") : nullptr;
  ok &= expect(rsiFacts != nullptr, "pr phi-guard RSI facts missing");
  ok &= expect(rsiFacts != nullptr &&
                   maskEquals(rsiFacts->EntryDemanded, 64, 0),
               "pr phi-guard RSI EntryDemanded mismatch");
  ok &= expect(rsiFacts != nullptr &&
                   maskEquals(rsiFacts->EntryObserved, 64, 0),
               "pr phi-guard RSI EntryObserved mismatch");
  return ok && verifyOk(module, "module failed verifier after pr phi-guard test");
}

// 正例 1（add 常量偏移剥离）：header 块内 i64 guardPhi 与 valuePhi 配对，
// 分支条件为 icmp eq (add guardPhi, 1), 0（php-ffi FUN_1c570 形态）。
// store 出边要求 guardPhi != -1；predEntry 入边 guardPhi=-1 与守卫矛盾，
// 被剪掉，%R9.entry 不进入 EntryDemanded。
bool testPhiGuardAddOffsetIcmpPrunesEntryR9() {
  llvm::LLVMContext context;
  llvm::Module module("demand-phi-guard-add-offset", context);
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i1}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage,
      "phi_guard_add_offset", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *predDefined =
      llvm::BasicBlock::Create(context, "pred_defined", function);
  llvm::BasicBlock *predEntry =
      llvm::BasicBlock::Create(context, "pred_entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *storeBlock =
      llvm::BasicBlock::Create(context, "store_bb", function);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip_bb", function);

  llvm::IRBuilder<> entryBuilder(entry);
  entryBuilder.CreateCondBr(function->getArg(0), predEntry, predDefined);

  llvm::IRBuilder<> definedBuilder(predDefined);
  definedBuilder.CreateBr(header);

  llvm::IRBuilder<> entryReadBuilder(predEntry);
  llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
      entryReadBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
      r9, i64, 64, 0, nullptr, "R9.entry");
  entryReadBuilder.CreateBr(header);

  llvm::IRBuilder<> headerBuilder(header);
  llvm::PHINode *guardPhi = headerBuilder.CreatePHI(i64, 2, "guard_phi");
  llvm::PHINode *valuePhi = headerBuilder.CreatePHI(i64, 2, "val");
  guardPhi->addIncoming(llvm::ConstantInt::get(i64, 0), predDefined);
  guardPhi->addIncoming(llvm::ConstantInt::get(i64, ~0ULL), predEntry);
  valuePhi->addIncoming(llvm::ConstantInt::get(i64, 9), predDefined);
  valuePhi->addIncoming(entryR9, predEntry);
  llvm::Value *offset =
      headerBuilder.CreateAdd(guardPhi, llvm::ConstantInt::get(i64, 1),
                              "guard_offset");
  llvm::Value *guard =
      headerBuilder.CreateICmpEQ(offset, llvm::ConstantInt::get(i64, 0),
                                 "guard_eq");
  headerBuilder.CreateCondBr(guard, skipBlock, storeBlock);

  llvm::IRBuilder<> storeBuilder(storeBlock);
  storeBuilder.CreateStore(valuePhi, sink);
  storeBuilder.CreateRetVoid();

  llvm::IRBuilder<> skipBuilder(skipBlock);
  skipBuilder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "R9",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "phi_guard_add_offset");
  bool ok = expect(facts != nullptr, "add-offset phi-guard facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *r9Facts =
      facts != nullptr ? registerFacts(*facts, "R9") : nullptr;
  ok &= expect(r9Facts != nullptr, "add-offset phi-guard R9 facts missing");
  ok &= expect(r9Facts != nullptr && maskEquals(r9Facts->EntryDemanded, 64, 0),
               "add-offset phi guard did not prune R9.entry");
  ok &= expect(r9Facts != nullptr && maskEquals(r9Facts->EntryObserved, 64, 0),
               "add-offset phi guard did not prune R9 entry observation");
  return ok && verifyOk(module, "module failed verifier after add-offset test");
}

// 多前驱全覆盖 PHI 守卫用例：header 块内 flag/value 两个配对 PHI；
// valuePhi 在 predA 入边承载 R9.entry（flag=1），在 predB 入边承载常量 9
// （flag=0）。useBB 有 pred1/pred2 两个可达前驱，idom(useBB)=dispatch 无守卫。
// mode 0（正例）：pred1/pred2 的出边都蕴含 flag==0，predA 入边被剪掉；
// mode 1（负例）：pred1 有守卫、pred2 无守卫（无条件跳 useBB），不剪枝；
// mode 2（负例）：pred2 的守卫蕴含 flag==1，与 predA 入边不矛盾，不剪枝。
bool runAllPredsPhiGuardCase(const char *moduleName, const char *functionName,
                             int mode, uint64_t expectedMask,
                             const char *failureLabel) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i1, i1}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *predA =
      llvm::BasicBlock::Create(context, "pred_a", function);
  llvm::BasicBlock *predB =
      llvm::BasicBlock::Create(context, "pred_b", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *dispatch =
      llvm::BasicBlock::Create(context, "dispatch", function);
  llvm::BasicBlock *pred1 =
      llvm::BasicBlock::Create(context, "pred1", function);
  llvm::BasicBlock *pred2 =
      llvm::BasicBlock::Create(context, "pred2", function);
  llvm::BasicBlock *useBB =
      llvm::BasicBlock::Create(context, "use_bb", function);
  llvm::BasicBlock *exit1 =
      llvm::BasicBlock::Create(context, "exit1", function);
  llvm::BasicBlock *exit2 =
      llvm::BasicBlock::Create(context, "exit2", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
      entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9,
      i64, 64, 0, nullptr, "R9.entry");
  entryBuilder.CreateCondBr(function->getArg(0), predA, predB);

  llvm::IRBuilder<> predABuilder(predA);
  predABuilder.CreateBr(header);
  llvm::IRBuilder<> predBBuilder(predB);
  predBBuilder.CreateBr(header);

  llvm::IRBuilder<> headerBuilder(header);
  llvm::PHINode *flagPhi = headerBuilder.CreatePHI(i8, 2, "flag");
  llvm::PHINode *valuePhi = headerBuilder.CreatePHI(i64, 2, "val");
  flagPhi->addIncoming(llvm::ConstantInt::get(i8, 1), predA);
  flagPhi->addIncoming(llvm::ConstantInt::get(i8, 0), predB);
  valuePhi->addIncoming(entryR9, predA);
  valuePhi->addIncoming(llvm::ConstantInt::get(i64, 9), predB);
  headerBuilder.CreateBr(dispatch);

  llvm::IRBuilder<> dispatchBuilder(dispatch);
  dispatchBuilder.CreateCondBr(function->getArg(1), pred1, pred2);

  llvm::IRBuilder<> pred1Builder(pred1);
  llvm::Value *cmp1 = pred1Builder.CreateICmpEQ(
      flagPhi, llvm::ConstantInt::get(i8, 0), "flag_is_zero");
  pred1Builder.CreateCondBr(cmp1, useBB, exit1);

  llvm::IRBuilder<> pred2Builder(pred2);
  if (mode == 1) {
    pred2Builder.CreateBr(useBB);
  } else {
    llvm::Value *cmp2 = pred2Builder.CreateICmpEQ(
        flagPhi, llvm::ConstantInt::get(i8, mode == 2 ? 1 : 0),
        "flag_is_expected");
    pred2Builder.CreateCondBr(cmp2, useBB, exit2);
  }

  llvm::IRBuilder<> useBuilder(useBB);
  useBuilder.CreateStore(valuePhi, sink);
  useBuilder.CreateRetVoid();

  llvm::IRBuilder<> exit1Builder(exit1);
  exit1Builder.CreateRetVoid();
  llvm::IRBuilder<> exit2Builder(exit2);
  exit2Builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "R9",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "all-preds phi-guard facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *r9Facts =
      facts != nullptr ? registerFacts(*facts, "R9") : nullptr;
  ok &= expect(r9Facts != nullptr, "all-preds phi-guard R9 facts missing");
  ok &= expect(r9Facts != nullptr &&
                   maskEquals(r9Facts->EntryDemanded, 64, expectedMask),
               failureLabel);
  ok &= expect(r9Facts != nullptr &&
                   maskEquals(r9Facts->EntryObserved, 64, expectedMask),
               failureLabel);
  return ok && verifyOk(module,
                        "module failed verifier after all-preds phi-guard test");
}

// 正例 2：两个前驱 pred1/pred2 到 useBB 的出边都蕴含 flag==0，predA 的
// valuePhi 入边（flag=1）与所有前驱守卫矛盾，被剪掉，R9 入口不被需求。
bool testPhiGuardAllPredsPrunesEntryR9() {
  return runAllPredsPhiGuardCase(
      "demand-phi-guard-allpreds-pos", "phi_guard_allpreds_pos", 0, 0,
      "all-preds phi guard did not prune R9.entry");
}

// 负例：仅一个前驱有守卫（另一些无守卫或与该入边不矛盾），不得剪枝，
// 保守保留 R9.entry 需求。
bool testPhiGuardPartialPredsKeepsEntryR9() {
  bool ok = runAllPredsPhiGuardCase(
      "demand-phi-guard-allpreds-neg-noguard",
      "phi_guard_allpreds_neg_noguard", 1, ~0ULL,
      "unguarded predecessor edge pruned R9.entry");
  ok &= runAllPredsPhiGuardCase(
      "demand-phi-guard-allpreds-neg-noncontra",
      "phi_guard_allpreds_neg_noncontra", 2, ~0ULL,
      "non-contradicting predecessor guard pruned R9.entry");
  return ok;
}

enum class FramePartialCase {
  NonEscaping,
  EscapedSafeLow,
  EscapedAtBound,
  EscapedNoLoad,
  EscapedSameBlockVarArg,
  EscapedSameBlockInternalVarArg,
  DynamicEscape,
  DynamicLoad,
  ReversedSubEscape,
  ConstantMulEscape,
};

// 帧槽按位投影公共构造：入口寄存器 trunc i32 后 spill 到帧槽，reload 后
// trunc i16 存入 sink。投影正确时入口只被需求低 16 位；保守路径保留
// spill 的全部 32 位（低 32 位入口掩码）。
bool runFramePartialDemandCase(FramePartialCase mode,
                               const char *moduleName,
                               const char *functionName, const char *regName,
                               int64_t spillOffset, int64_t escapeOffset,
                               uint64_t expectedMask,
                               const char *expectedMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i16 = llvm::Type::getInt16Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *reg = createRegisterGlobal(module, regName);
  (void)createRegisterGlobal(module, "RSP");
  auto *sink16 = new llvm::GlobalVariable(
      module, i16, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_partial_sink16");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "frame_partial_sink32");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "frame_escape_sink", module);
  (void)escapeSink;
  llvm::Function *knownCall = llvm::Function::Create(
      llvm::FunctionType::get(i64, {}, false),
      llvm::GlobalValue::ExternalLinkage, "__errno_location", module);
  (void)knownCall;
  llvm::Function *varargSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, true),
      llvm::GlobalValue::ExternalLinkage, "frame_vararg_sink", module);
  (void)varargSink;
  // 内部变参 callee 的 Demand 输入形态：带 !notdec.vararg 元数据、但函数
  // 类型尚未重建为变参（与 Phase 1 输出一致）。
  llvm::Function *internalVarArgCallee = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::InternalLinkage, "frame_internal_vararg_callee",
      module);
  internalVarArgCallee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=6")}));
  {
    llvm::IRBuilder<> calleeBuilder(
        llvm::BasicBlock::Create(context, "entry", internalVarArgCallee));
    calleeBuilder.CreateRetVoid();
  }

  bool needsDynArg =
      mode == FramePartialCase::DynamicEscape ||
      mode == FramePartialCase::DynamicLoad;
  bool hasLoad = mode != FramePartialCase::EscapedNoLoad;
  bool varargAfterStore = mode == FramePartialCase::EscapedNoLoad ||
                          mode == FramePartialCase::EscapedSameBlockVarArg ||
                          mode == FramePartialCase::EscapedSameBlockInternalVarArg;
  llvm::Type *functionReturn = llvm::Type::getVoidTy(context);
  llvm::FunctionType *functionType =
      needsDynArg
          ? llvm::FunctionType::get(functionReturn, {i64}, false)
          : llvm::FunctionType::get(functionReturn, {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::Value *dynArg = needsDynArg ? function->getArg(0) : nullptr;
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  std::string entryName = std::string(regName) + ".entry";
  llvm::Value *entryReg = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, reg, i64,
      64, 0, nullptr, entryName);
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 256),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  if (escapeOffset >= 0) {
    llvm::Value *escapeSlot = builder.CreateInBoundsGEP(
        builder.getInt8Ty(), frame, {builder.getInt64(escapeOffset)},
        "frame.escape_slot");
    llvm::Value *escapeInt =
        builder.CreatePtrToInt(escapeSlot, i64, "frame.escape_int");
    if (mode == FramePartialCase::ReversedSubEscape) {
      llvm::Value *reversedSub = builder.CreateSub(
          builder.getInt64(224), escapeInt, "frame.escape_int.reversed_sub");
      builder.CreateCall(escapeSink, {reversedSub});
    } else if (mode == FramePartialCase::ConstantMulEscape) {
      llvm::Value *constantMul = builder.CreateMul(
          escapeInt, builder.getInt64(2), "frame.escape_int.constant_mul");
      builder.CreateCall(escapeSink, {constantMul});
    } else {
      builder.CreateCall(escapeSink, {escapeInt});
    }
  }
  if (mode == FramePartialCase::DynamicEscape) {
    llvm::Value *frameInt = builder.CreatePtrToInt(frame, i64, "frame.int");
    llvm::Value *dynEscape =
        builder.CreateAdd(frameInt, dynArg, "frame.int.dyn");
    builder.CreateCall(escapeSink, {dynEscape});
  }
  llvm::Value *spillVal = builder.CreateTrunc(entryReg, i32, "spill");
  llvm::Value *spillSlot = builder.CreateInBoundsGEP(
      builder.getInt8Ty(), frame, {builder.getInt64(spillOffset)},
      "frame.spill_slot");
  builder.CreateStore(spillVal, spillSlot);
  if (varargAfterStore) {
    builder.CreateCall(
        mode == FramePartialCase::EscapedSameBlockInternalVarArg
            ? internalVarArgCallee
            : varargSink,
        {llvm::ConstantInt::get(i64, 0)});
  } else {
    builder.CreateCall(knownCall);
  }
  if (hasLoad) {
    llvm::Value *reloaded =
        builder.CreateLoad(i32, spillSlot, "frame.reload");
    llvm::Value *low16 = builder.CreateTrunc(reloaded, i16, "frame.low16");
    builder.CreateStore(low16, sink16);
  }
  if (mode == FramePartialCase::DynamicLoad) {
    llvm::Value *dynSlot = builder.CreateInBoundsGEP(
        builder.getInt8Ty(), frame, {dynArg}, "frame.dyn_slot");
    llvm::Value *dynLoaded = builder.CreateLoad(i32, dynSlot, "frame.dyn_load");
    builder.CreateStore(dynLoaded, sink32);
  }
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, regName,
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "frame partial demand facts missing");
  ok &= expect(summary.IrUnchanged, "frame partial demand modified the module");
  if (facts != nullptr) {
    const auto *regFacts = registerFacts(*facts, regName);
    ok &= expect(regFacts != nullptr, "frame partial demand reg facts missing");
    ok &= expect(regFacts != nullptr &&
                     maskEquals(regFacts->EntryDemanded, 64, expectedMask),
                 expectedMessage);
    ok &= expect(regFacts != nullptr &&
                     maskEquals(regFacts->EntryObserved, 64, expectedMask),
                 expectedMessage);
  }
  return ok && verifyOk(module,
                        "module failed verifier after frame partial demand");
}

// 正例 1：未逃逸帧 32-bit spill + trunc i16 reload，高 16 位不被需求。
bool testNonEscapingFrameLoadProjectsPartialDemandBits() {
  return runFramePartialDemandCase(FramePartialCase::NonEscaping,
                                   "demand-frame-partial-none", "frame_partial_none",
                                   "RCX", /*spillOffset=*/16,
                                   /*escapeOffset=*/-1, 0xffffULL,
                                   "non-escaping frame load kept high 16 bits");
}

// 正例 2：逃逸帧低区 spill 跨已知非变参外部调用后 trunc i16 reload，
// 高 16 位不被需求。
bool testEscapedFrameSafeLowLocalSpillProjectsPartialDemandBits() {
  return runFramePartialDemandCase(
      FramePartialCase::EscapedSafeLow, "demand-frame-partial-safe-low",
      "frame_partial_safe_low", "RDX", /*spillOffset=*/76,
      /*escapeOffset=*/112, 0xffffULL,
      "safe-low escaped frame spill kept high 16 bits");
}

// 负例 1：逃逸偏移及以上的槽位保守保留高 16 位需求。
bool testEscapedFrameAtOrAboveEscapeBoundKeepsFullDemand() {
  return runFramePartialDemandCase(
      FramePartialCase::EscapedAtBound, "demand-frame-partial-at-bound",
      "frame_partial_at_bound", "RDX", /*spillOffset=*/112,
      /*escapeOffset=*/112, 0xffffffffULL,
      "at-bound escaped frame spill lost its high 16 bits");
}

// 负例 2：无 load 的低区传出栈实参槽保守保留需求。
bool testEscapedFrameSafeLowWithoutLoadKeepsOutgoingStackArgDemand() {
  return runFramePartialDemandCase(
      FramePartialCase::EscapedNoLoad, "demand-frame-partial-no-load",
      "frame_partial_no_load", "RDX", /*spillOffset=*/0,
      /*escapeOffset=*/112, 0xffffffffULL,
      "load-less safe-low outgoing store lost its demand");
}

// 负例 3：同块紧邻变参外部调用的低区 store 即使别处有 load 也保守保留。
bool testEscapedFrameSafeLowBeforeSameBlockVarArgCallKeepsDemand() {
  return runFramePartialDemandCase(
      FramePartialCase::EscapedSameBlockVarArg,
      "demand-frame-partial-vararg", "frame_partial_vararg", "RDX",
      /*spillOffset=*/16, /*escapeOffset=*/112, 0xffffffffULL,
      "safe-low store before same-block vararg call lost its demand");
}

// 负例 3b：同块紧邻内部变参调用（仅 !notdec.vararg 元数据、类型未重建）
// 时安全低区同样不得把 store 当死 store 跳过；否则溢出实参的生产者
// （如 proper_name_lite 的 RAX 返回）会被误裁为 void。
bool testEscapedFrameSafeLowBeforeInternalVarArgCallKeepsDemand() {
  return runFramePartialDemandCase(
      FramePartialCase::EscapedSameBlockInternalVarArg,
      "demand-frame-partial-internal-vararg", "frame_partial_internal_vararg",
      "RDX", /*spillOffset=*/16, /*escapeOffset=*/112, 0xffffffffULL,
      "safe-low store before same-block internal vararg call lost its "
      "demand");
}

// 正例：未逃逸帧上写到内部变参溢出传出槽（overflow_arg_area）的 store
// 没有任何 frame load；必须经调用点溢出槽探测进入使用闭包，生产该值的
// 入口值（proper_name_lite 返回经 caller 搬运的形态）保留全宽需求。
bool testInternalVarArgOverflowStackStoreDemandsProducer() {
  llvm::LLVMContext context;
  llvm::Module module("demand-internal-vararg-overflow-stack", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::InternalLinkage, "overflow_stack_callee", module);
  callee->setMetadata(
      "notdec.vararg",
      llvm::MDNode::get(context,
                        {llvm::MDString::get(context, "fixed_gp=6")}));
  {
    llvm::IRBuilder<> calleeBuilder(
        llvm::BasicBlock::Create(context, "entry", callee));
    calleeBuilder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "overflow_stack_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64, 64, 0, nullptr, "RDX.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 256),
                             nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    // 第一个溢出传出槽：测试 ABI 无固定栈形参且 StackShift=0，槽在 frame+0。
    llvm::Value *producer = builder.CreateTrunc(entryRdx, i32, "producer");
    llvm::Value *overflowSlot = builder.CreateInBoundsGEP(
        builder.getInt8Ty(), frame, {builder.getInt64(0)}, "frame.overflow_slot");
    builder.CreateStore(producer, overflowSlot);
    builder.CreateCall(callee, {llvm::ConstantInt::get(i64, 0)});
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*caller, "RDX", llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "overflow_stack_caller");
  bool ok = expect(facts != nullptr, "overflow stack caller facts missing");
  if (facts != nullptr) {
    const auto *rdxFacts = registerFacts(*facts, "RDX");
    ok &= expect(rdxFacts != nullptr && maskEquals(rdxFacts->EntryDemanded, 64,
                                                  0xffffffffULL),
                 "internal vararg overflow stack store did not demand its "
                 "producer");
    ok &= expect(rdxFacts != nullptr && maskEquals(rdxFacts->EntryObserved, 64,
                                                  0xffffffffULL),
                 "internal vararg overflow stack store was not observed");
  }
  return ok && verifyOk(module,
                        "module failed verifier after internal vararg "
                        "overflow stack store");
}

// 负例 4：动态偏移逃逸或动态偏移 load 禁用安全低区。
bool testEscapedFrameDynamicOffsetEscapeDisablesSafeLowBound() {
  bool ok = runFramePartialDemandCase(
      FramePartialCase::DynamicEscape, "demand-frame-partial-dyn-escape",
      "frame_partial_dyn_escape", "RDX", /*spillOffset=*/76,
      /*escapeOffset=*/-1, 0xffffffffULL,
      "dynamic-offset escape kept a safe-low bound");
  ok &= runFramePartialDemandCase(
      FramePartialCase::DynamicLoad, "demand-frame-partial-dyn-load",
      "frame_partial_dyn_load", "RDX", /*spillOffset=*/76,
      /*escapeOffset=*/112, 0xffffffffULL,
      "dynamic-offset load kept a safe-low bound");
  return ok;
}

// 负例 5：逃逸值经反向 Sub（C - escapeInt）或常量 Mul 派生后 origin 必须
// 降级为未知并按未知偏移逃逸，安全低区禁用、低区 spill 保守保留全宽需求。
bool testEscapedFrameArithmeticDerivedEscapeDegradesOrigin() {
  bool ok = runFramePartialDemandCase(
      FramePartialCase::ReversedSubEscape,
      "demand-frame-partial-reversed-sub", "frame_partial_reversed_sub",
      "RDX", /*spillOffset=*/76, /*escapeOffset=*/112, 0xffffffffULL,
      "reversed-sub escape kept a safe-low bound");
  ok &= runFramePartialDemandCase(
      FramePartialCase::ConstantMulEscape,
      "demand-frame-partial-constant-mul", "frame_partial_constant_mul",
      "RDX", /*spillOffset=*/76, /*escapeOffset=*/112, 0xffffffffULL,
      "constant-mul escape kept a safe-low bound");
  return ok;
}

// ptrtoint 锚点共现判据的公共构造：entry 块有指向
// notdec_stack.native + 8 的 ptrtoint（经 entry 内常量 add 派生），实际
// 外部逃逸调用只在 escapeBB；R14 保存只在 saveBB（store entryR14 到
// 同一偏移 8 并 load 恢复到 R14.exit）。
// layout 0（正例）：entry 按条件分流到两块，两块直接返回、互不可达；
// layout 1（负例 1）：saveBB 无条件跳 escapeBB，store 可达逃逸调用；
// layout 2（负例 2）：escapeBB 无条件跳 saveBB，逃逸调用可达 store。
bool runPtrToIntBranchR14Case(const char *moduleName,
                              const char *functionName, int layout,
                              uint64_t expectedObserved,
                              const char *observedMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachR14TestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  (void)createRegisterGlobal(module, "RSP");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  llvm::FunctionCallee escapeSink = module.getOrInsertFunction(
      "ptrtoint_branch_escape_sink",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false));
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i1}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *escapeBB =
      llvm::BasicBlock::Create(context, "branch_escape", function);
  llvm::BasicBlock *saveBB =
      llvm::BasicBlock::Create(context, "branch_save", function);

  llvm::Value *entryR14 = nullptr;
  llvm::Value *slot = nullptr;
  llvm::Value *escapedAddr = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    entryR14 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r14,
        i64, 64, 0, nullptr, "R14.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(llvm::ArrayType::get(i8, 32), nullptr,
                             "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    slot = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(8)},
                                     "frame.saved_r14");
    llvm::Value *frameInt =
        builder.CreatePtrToInt(slot, i64, "frame.int.slot");
    // 常量 add 在 entry 内：须穿透它才能找到分支内的实际调用。
    escapedAddr =
        builder.CreateAdd(frameInt, builder.getInt64(4), "frame.int.escape");
    if (layout == 0) {
      builder.CreateCondBr(function->getArg(0), escapeBB, saveBB);
    } else if (layout == 1) {
      builder.CreateBr(saveBB);
    } else {
      builder.CreateBr(escapeBB);
    }
  }

  {
    llvm::IRBuilder<> builder(escapeBB);
    builder.CreateCall(escapeSink, {escapedAddr});
    if (layout == 2) {
      builder.CreateBr(saveBB);
    } else {
      builder.CreateRetVoid();
    }
  }

  {
    llvm::IRBuilder<> builder(saveBB);
    builder.CreateStore(entryR14, slot);
    llvm::Value *restored =
        builder.CreateLoad(i64, slot, "r14.restored");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r14,
        i64, 64, 0, restored, "R14.exit");
    if (layout == 1) {
      builder.CreateBr(escapeBB);
    } else {
      builder.CreateRetVoid();
    }
  }

  overrideRegisterSummaryMasks(*function, "R14", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "ptrtoint branch R14 function facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *r14Facts =
      facts != nullptr ? registerFacts(*facts, "R14") : nullptr;
  ok &= expect(r14Facts != nullptr, "ptrtoint branch R14 register facts missing");
  ok &= expect(r14Facts != nullptr &&
                   maskEquals(r14Facts->EntryObserved, 64, expectedObserved),
               observedMessage);
  if (expectedObserved == 0) {
    ok &= expect(r14Facts != nullptr &&
                     maskEquals(r14Facts->EntryDemanded, 64, 0),
                 "mutually exclusive ptrtoint escape demanded the R14 entry");
  }
  return ok && verifyOk(module,
                        "module failed verifier after ptrtoint branch R14 test");
}

// 正例：ptrtoint 的外部逃逸只在与 R14 保存互斥的分支，保存可证保留
// 并跳过，R14 不进入 EntryObserved / EntryDemanded。
bool testPtrToIntMutuallyExclusiveBranchDoesNotEscapeR14Save() {
  return runPtrToIntBranchR14Case(
      "demand-ptrtoint-branch-mutex", "ptrtoint_branch_mutex_r14",
      /*layout=*/0, /*expectedObserved=*/0,
      "mutually exclusive ptrtoint escape observed the preserved R14 save");
}

// 负例 1：逃逸调用从 R14 保存 store 可达，不得跳过，R14 进入
// EntryObserved。
bool testPtrToIntEscapeReachableAfterR14SaveKeepsEntryObserved() {
  return runPtrToIntBranchR14Case(
      "demand-ptrtoint-branch-after-save", "ptrtoint_branch_after_r14",
      /*layout=*/1, /*expectedObserved=*/~0ULL,
      "ptrtoint escape after the R14 save lost its EntryObserved bits");
}

// 负例 2：R14 保存 store 从逃逸调用可达，不得跳过，R14 进入
// EntryObserved。
bool testPtrToIntEscapeReachingR14SaveKeepsEntryObserved() {
  return runPtrToIntBranchR14Case(
      "demand-ptrtoint-branch-before-save", "ptrtoint_branch_before_r14",
      /*layout=*/2, /*expectedObserved=*/~0ULL,
      "ptrtoint escape reaching the R14 save lost its EntryObserved bits");
}

// 正例 1（raw_hasher 复现）：llvm.fshl 是产生值的 LLVM intrinsic，不是 ABI
// 调用点，但其操作数仍必须传播被观察位。%RDI.entry 经 fshl + urem 喂给
// exit(@RAX) ⇒ @RDI 全 64 位进入 EntryDemanded；修复前 processValue 对
// !isAnalyzableCall 直接返回会误判 @RDI 零需求、整函数折叠成 ret 0。
bool testFshlIntrinsicDemandsEntryOperands() {
  llvm::LLVMContext context;
  llvm::Module module("demand-fshl-intrinsic", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI"});
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");

  llvm::Function *fshl = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::fshl, {i64});
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "raw_hasher_like",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi, i64,
      64, 0, nullptr, "RDI.entry");
  llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi, i64,
      64, 0, nullptr, "RSI.entry");
  llvm::Value *shifted = builder.CreateCall(
      fshl,
      {entryRdi, entryRdi, llvm::ConstantInt::get(i64, 61)},
      "fshl");
  llvm::Value *quotient = builder.CreateURem(shifted, entryRsi, "urem");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
      64, 0, quotient, "RAX.exit");
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "RDI",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*function, "RSI",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*function, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  const auto *facts = functionFacts(summary, "raw_hasher_like");
  ok &= expect(facts != nullptr, "fshl function facts missing");
  const auto *rdiFacts =
      facts != nullptr ? registerFacts(*facts, "RDI") : nullptr;
  const auto *rsiFacts =
      facts != nullptr ? registerFacts(*facts, "RSI") : nullptr;
  ok &= expect(rdiFacts != nullptr, "fshl RDI facts missing");
  ok &= expect(rdiFacts != nullptr &&
                   maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
               "llvm.fshl operands did not demand all 64 entry bits");
  ok &= expect(rsiFacts != nullptr, "fshl RSI facts missing");
  ok &= expect(rsiFacts != nullptr &&
                   maskEquals(rsiFacts->EntryDemanded, 64, ~0ULL),
               "urem operand did not demand all 64 entry bits");
  return ok && verifyOk(module, "module failed verifier after fshl demand");
}

// 正例 2（count_leading_zeros_ll 复现）：%RDI.entry 经 llvm.ctlz.i64
// 喂给 exit(@RAX) ⇒ @RDI 进入 EntryDemanded。
bool testCtlzIntrinsicDemandsEntryOperand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-ctlz-intrinsic", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");

  llvm::Function *ctlz = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::ctlz, {i64});
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "ctlz_like", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi, i64,
      64, 0, nullptr, "RDI.entry");
  llvm::Value *counted = builder.CreateCall(
      ctlz, {entryRdi, llvm::ConstantInt::get(i1, true)}, "ctlz");
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
      64, 0, counted, "RAX.exit");
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "RDI",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*function, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  const auto *facts = functionFacts(summary, "ctlz_like");
  ok &= expect(facts != nullptr, "ctlz function facts missing");
  const auto *rdiFacts =
      facts != nullptr ? registerFacts(*facts, "RDI") : nullptr;
  ok &= expect(rdiFacts != nullptr, "ctlz RDI facts missing");
  ok &= expect(rdiFacts != nullptr &&
                   maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
               "llvm.ctlz operand did not demand all 64 entry bits");
  return ok && verifyOk(module, "module failed verifier after ctlz demand");
}

// 负例：notdec.register.native_frame.keep(ptr %frame) 是辅助标记而非真实
// 调用，其参数不得拉入需求：入口值只存进未被 load 的帧槽时不被观察，
// @RDI 不得进入 EntryObserved / EntryDemanded。
bool testNativeFrameKeepDoesNotDemandEntryValue() {
  llvm::LLVMContext context;
  llvm::Module module("demand-native-frame-keep", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "frame_keep_only",
      module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi, i64,
      64, 0, nullptr, "RDI.entry");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot =
      builder.CreateInBoundsGEP(builder.getInt8Ty(), frame,
                                {builder.getInt64(8)}, "frame.slot");
  builder.CreateStore(entryRdi, slot);
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "RDI",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = true;
  const auto *facts = functionFacts(summary, "frame_keep_only");
  ok &= expect(facts != nullptr, "frame keep function facts missing");
  const auto *rdiFacts =
      facts != nullptr ? registerFacts(*facts, "RDI") : nullptr;
  ok &= expect(rdiFacts != nullptr, "frame keep RDI facts missing");
  ok &= expect(rdiFacts != nullptr &&
                   maskEquals(rdiFacts->EntryDemanded, 64, 0),
               "native_frame.keep pulled a false RDI entry demand");
  ok &= expect(rdiFacts != nullptr &&
                   maskEquals(rdiFacts->EntryObserved, 64, 0),
               "native_frame.keep pulled a false RDI entry observation");
  return ok && verifyOk(module,
                        "module failed verifier after native frame keep");
}

// 传出栈实参窄写（xdectoumax 形状）：声明型 callee 的第 7 参是 8B 整数栈
// 槽（!notdec.external_inputs 的 S 槽，StackOffset=8/StackSize=8），caller
// 只以 4B `store i32 %R9.entry_part` 同起点（frame+0）写入。Phase 2 必须把
// 该窄写的 value 入队观察，使 R9 的低 32 位进入 EntryDemanded；若窄写之后
// 还有覆盖整槽的 store，则旧窄写被杀死，不得再拉入 R9 需求。
bool runOutgoingNarrowStackStoreCase(bool coverAfter,
                                     const char *moduleName,
                                     const char *callerName,
                                     uint64_t expectedR9Demand) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  for (const char *name : {"RDI", "RSI", "RDX", "RCX", "R8", "R9", "RAX"}) {
    (void)createRegisterGlobal(module, name);
  }
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9Global = module.getGlobalVariable("R9");

  // 声明型 callee：槽位证据只有 Phase 1 交接的推断外部形状（含 S 栈槽）。
  llvm::Function *callee = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::ExternalLinkage, "narrow_stack_callee", module);
  llvm::NamedMDNode *externalInputs =
      module.getOrInsertNamedMetadata("notdec.external_inputs");
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "callee=narrow_stack_callee"),
      llvm::MDString::get(context, "fixed=7"),
      llvm::MDString::get(context, "vararg=0"),
      llvm::MDString::get(context, "maxargs=0"),
      llvm::MDString::get(context, "inputs=R,RDI,,0,0,0,0,64,0;"
                                   "R,RSI,,0,0,0,0,64,0;"
                                   "R,RDX,,0,0,0,0,64,0;"
                                   "R,RCX,,0,0,0,0,64,0;"
                                   "R,R8,,0,0,0,0,64,0;"
                                   "R,R9,,0,0,0,0,64,0;"
                                   "S,,stack,8,8,8,0,64,0"),
  };
  externalInputs->addOperand(llvm::MDNode::get(context, fields));

  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                              {llvm::PointerType::get(context, 0)}, false));
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9Global,
      i64, 64, 0, nullptr, "R9.entry");
  llvm::Value *entryPart = builder.CreateTrunc(entryR9, i32, "R9.entry_part");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32),
                           nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot0 = builder.CreateInBoundsGEP(
      builder.getInt8Ty(), frame, {builder.getInt64(0)}, "frame.slot0");
  builder.CreateStore(entryPart, slot0);
  if (coverAfter) {
    builder.CreateStore(
        llvm::ConstantInt::get(i64, 0x1122334455667788ULL), slot0);
  }
  builder.CreateCall(callee);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, callerName);
  bool ok = expect(facts != nullptr, "narrow stack caller facts missing");
  const auto *r9Facts =
      facts != nullptr ? registerFacts(*facts, "R9") : nullptr;
  ok &= expect(r9Facts != nullptr, "narrow stack caller R9 facts missing");
  ok &= expect(r9Facts != nullptr &&
                   maskEquals(r9Facts->EntryDemanded, 64, expectedR9Demand),
               coverAfter
                   ? "covered narrow stack store still demanded the R9 entry"
                   : "same-offset narrow stack store was not observed");
  return ok && verifyOk(module,
                         "module failed verifier after narrow stack demand");
}

// 正例：4B store i32 同起点写入 8B 声明 callee 栈槽，R9 低 32 位被观察。
bool testOutgoingNarrowStackStoreDemandsEntry() {
  return runOutgoingNarrowStackStoreCase(
      /*coverAfter=*/false, "demand-outgoing-narrow-stack",
      "narrow_stack_caller", 0xffffffffULL);
}

// 负例：窄写之后同槽有整宽覆盖 store，旧窄写不得再拉入 R9 需求。
bool testOutgoingNarrowStackStoreCoveredAfterDoesNotDemandEntry() {
  return runOutgoingNarrowStackStoreCase(
      /*coverAfter=*/true, "demand-outgoing-narrow-stack-covered",
      "narrow_stack_covered_caller", 0);
}

// 正例：tail call（jmp 不压返回地址）经 callsite_sp(%RSP.entry) 覆盖
// [%RSP.entry+8] 传出栈参。Phase 2 必须按 delta = StackOffset（不减
// StackShift）找到该 store，观察其值并把依赖的入口寄存器 R9 纳入需求；
// 若误减 StackShift 查 offset 0 则漏观察。
bool testTailCallDynamicSpStackStoreDemandsEntry() {
  llvm::LLVMContext context;
  llvm::Module module("demand-tail-call-dynamic-sp-stack-store", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  (void)createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tail_call_stack_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tail_call_stack_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *calleeRsp = builder.CreateLoad(i64, rsp, "RSP.entry");
    llvm::Value *address = builder.CreateAdd(
        calleeRsp, llvm::ConstantInt::get(i64, 8), "stack8.address");
    llvm::Value *pointer =
        builder.CreateIntToPtr(address, llvm::PointerType::get(context, 0));
    llvm::Value *incoming =
        builder.CreateLoad(i64, pointer, "stack8.load");
    builder.CreateStore(incoming, sink);
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tail_call_stack_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9, i64,
        64, 0, nullptr, "R9.entry");
    llvm::Value *entryRsp = builder.CreateLoad(i64, rsp, "RSP.entry");
    llvm::Value *slotAddress = builder.CreateAdd(
        entryRsp, llvm::ConstantInt::get(i64, 8), "tail.slot.address");
    llvm::Value *slotPointer =
        builder.CreateIntToPtr(slotAddress, llvm::PointerType::get(context, 0));
    builder.CreateStore(entryR9, slotPointer);
    (void)notdec::bin2llvm::createNativeCallsiteSp(builder, entryRsp, 0);
    llvm::CallInst *tail = builder.CreateCall(callee);
    tail->setTailCall(true);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "tail_call_stack_caller");
  bool ok = expect(facts != nullptr, "tail call stack caller facts missing");
  const auto *r9Facts =
      facts != nullptr ? registerFacts(*facts, "R9") : nullptr;
  ok &= expect(r9Facts != nullptr, "tail call stack caller R9 facts missing");
  ok &= expect(r9Facts != nullptr &&
                   maskEquals(r9Facts->EntryDemanded, 64, ~0ULL),
               "tail call outgoing stack store did not demand its R9 producer");
  ok &= expect(r9Facts != nullptr &&
                   maskEquals(r9Facts->EntryObserved, 64, ~0ULL),
               "tail call outgoing stack store was not observed");
  return ok && verifyOk(module,
                        "module failed verifier after tail call stack demand");
}

void attachAArch64SubRegDemandAbi(llvm::Module &module,
                                  const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  auto addInput = [&](const std::string &name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 1;
    entry.MaxSize = isFloat ? 16 : 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Inputs.push_back(entry);
  };
  for (unsigned index = 0; index < 8; ++index) {
    addInput("q" + std::to_string(index), true);
    addInput("x" + std::to_string(index), false);
  }
  auto addOutput = [&](const std::string &name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 1;
    entry.MaxSize = isFloat ? 16 : 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Outputs.push_back(entry);
  };
  for (unsigned index = 0; index < 4; ++index) {
    addOutput("q" + std::to_string(index), true);
  }
  addOutput("x0", false);
  addOutput("x1", false);
  for (const char *name : {"d8", "x29", "x30", "sp"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  for (const char *name : {"x0", "x1", "x8"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

void attachWin64SubRegDemandAbi(llvm::Module &module,
                                const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  auto addInput = [&](const std::string &name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = isFloat ? 4 : 1;
    entry.MaxSize = 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Inputs.push_back(entry);
  };
  for (unsigned index = 0; index < 4; ++index) {
    addInput("XMM" + std::to_string(index) + "_Qa", true);
  }
  for (const char *name : {"RCX", "RDX", "R8", "R9"}) {
    addInput(name, false);
  }
  auto addOutput = [&](const std::string &name, bool isFloat) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = isFloat ? 4 : 1;
    entry.MaxSize = 8;
    if (isFloat) {
      entry.MetaType = "float";
    }
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    abi.Outputs.push_back(entry);
  };
  addOutput("XMM0_Qa", true);
  addOutput("RAX", false);
  for (unsigned index = 6; index < 16; ++index) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = "XMM" + std::to_string(index);
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

enum class SubRegDemandCase {
  DeadSave,
  Observed,
  LowClobber,
  WideBoundary,
};

bool runAArch64D8DemandCase(SubRegDemandCase mode, const char *moduleName,
                            const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SubRegDemandAbi(module, "__aarch64_d8_demand_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::Type::getInt128Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "aarch64_d8_demand_escape_sink",
      module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Type *boundaryType =
      mode == SubRegDemandCase::WideBoundary ? i128 : i64;
  uint32_t boundaryWidth = mode == SubRegDemandCase::WideBoundary ? 128 : 64;
  llvm::Value *entryD8 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, z8,
      boundaryType, boundaryWidth, 0, nullptr, "z8.d8.entry");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  builder.CreateStore(entryD8, slot);
  if (mode == SubRegDemandCase::Observed) {
    auto *observedSink = new llvm::GlobalVariable(
        module, boundaryType, false, llvm::GlobalValue::ExternalLinkage,
        nullptr, "aarch64_d8_observed_sink");
    llvm::Value *loaded =
        builder.CreateLoad(boundaryType, slot, "saved.d8.overlap_load");
    builder.CreateStore(loaded, observedSink);
  }
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt low64 = llvm::APInt::getLowBitsSet(256, 64);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  llvm::APInt mayUse =
      mode == SubRegDemandCase::Observed ? low64 : zero;
  llvm::APInt mayDef = high192;
  if (mode == SubRegDemandCase::LowClobber) {
    mayDef = low64;
  } else if (mode == SubRegDemandCase::WideBoundary) {
    mayDef = zero;
  }
  overrideRegisterSummaryMasks(*function, "z8", mayUse, full, mayDef);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "AArch64 d8 demand function facts missing");
  const auto *z8Facts =
      facts != nullptr ? registerFacts(*facts, "z8") : nullptr;
  ok &= expect(z8Facts != nullptr, "AArch64 d8 demand z8 facts missing");
  if (z8Facts != nullptr) {
    if (mode == SubRegDemandCase::DeadSave) {
      ok &= expect(z8Facts->EntryObserved.getBitWidth() == 256 &&
                       z8Facts->EntryObserved.isZero() &&
                       z8Facts->EntryDemanded.isZero(),
                   "dead d8 save polluted z8 entry observations/demands");
    } else if (mode == SubRegDemandCase::WideBoundary) {
      llvm::APInt low128 = llvm::APInt::getLowBitsSet(256, 128);
      ok &= expect(z8Facts->EntryObserved.getBitWidth() == 256 &&
                       (z8Facts->EntryObserved & low128) == low128,
                   "z8 boundary wider than d8 was treated as dead save");
    } else {
      ok &= expect(z8Facts->EntryObserved.getBitWidth() == 256 &&
                       (z8Facts->EntryObserved & low64) == low64,
                   mode == SubRegDemandCase::Observed
                       ? "observed d8 use was mistaken for a dead save"
                       : "clobbered d8 low bits were mistaken for a dead save");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after AArch64 d8 demand");
}

bool runWin64Xmm6DemandCase(SubRegDemandCase mode, const char *moduleName,
                            const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachWin64SubRegDemandAbi(module, "__win64_xmm6_demand_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::Type::getInt128Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *zmm6 =
      createRegisterGlobal(module, "ZMM6", zmmType, 4608 + 64 * 6, 64);
  (void)createRegisterGlobal(module, "RSP", i64, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "win64_xmm6_demand_escape_sink",
      module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryXmm6 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, zmm6,
      i128, 128, 0, nullptr, "ZMM6.xmm6.entry");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 96), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 32), "saved.xmm6.slot");
  builder.CreateStore(entryXmm6, slot);
  if (mode == SubRegDemandCase::Observed) {
    auto *observedSink = new llvm::GlobalVariable(
        module, i128, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "win64_xmm6_observed_sink");
    llvm::Value *loaded =
        builder.CreateLoad(i128, slot, "saved.xmm6.overlap_load");
    builder.CreateStore(loaded, observedSink);
  }
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(512);
  llvm::APInt zero(512, 0);
  llvm::APInt low128 = llvm::APInt::getLowBitsSet(512, 128);
  llvm::APInt high384 = llvm::APInt::getHighBitsSet(512, 384);
  llvm::APInt mayUse =
      mode == SubRegDemandCase::Observed ? low128 : zero;
  llvm::APInt mayDef =
      mode == SubRegDemandCase::LowClobber ? low128 : high384;
  if (mode == SubRegDemandCase::WideBoundary) {
    mayDef = zero;
  }
  overrideRegisterSummaryMasks(*function, "ZMM6", mayUse, full, mayDef);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok =
      expect(facts != nullptr, "Win64 XMM6 demand function facts missing");
  const auto *zmm6Facts =
      facts != nullptr ? registerFacts(*facts, "ZMM6") : nullptr;
  ok &= expect(zmm6Facts != nullptr, "Win64 XMM6 demand facts missing");
  if (zmm6Facts != nullptr) {
    if (mode == SubRegDemandCase::DeadSave) {
      ok &= expect(zmm6Facts->EntryObserved.getBitWidth() == 512 &&
                       zmm6Facts->EntryObserved.isZero() &&
                       zmm6Facts->EntryDemanded.isZero(),
                   "dead XMM6 save polluted ZMM6 entry observations/demands");
    } else {
      ok &= expect(
          zmm6Facts->EntryObserved.getBitWidth() == 512 &&
              (zmm6Facts->EntryObserved & low128) == low128,
          mode == SubRegDemandCase::Observed
              ? "observed XMM6 use was mistaken for a dead save"
              : "clobbered XMM6 low bits were mistaken for a dead save");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after Win64 XMM6 demand");
}

bool testAArch64D8SubRegDemandMasks() {
  return runAArch64D8DemandCase(SubRegDemandCase::DeadSave,
                                "demand-aarch64-d8-dead",
                                "aarch64_d8_demand_dead") &&
         runAArch64D8DemandCase(SubRegDemandCase::Observed,
                                "demand-aarch64-d8-observed",
                                "aarch64_d8_demand_observed") &&
         runAArch64D8DemandCase(SubRegDemandCase::LowClobber,
                                "demand-aarch64-d8-clobber",
                                "aarch64_d8_demand_clobber") &&
         runAArch64D8DemandCase(SubRegDemandCase::WideBoundary,
                                "demand-aarch64-d8-wide",
                                "aarch64_d8_demand_wide");
}

bool runAArch64D8BitAssembledSaveDemandCase(
    bool readHighSlice, const char *moduleName, const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SubRegDemandAbi(module, "__aarch64_d8_demand_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "aarch64_d8_bit_assembled_sink",
      module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryZ8 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, z8, zType,
      256, 0, nullptr, "z8.entry");
  llvm::Value *part = builder.CreateLShr(
      entryZ8, llvm::ConstantInt::get(zType, readHighSlice ? 64 : 32),
      "z8.entry.part.shr");
  llvm::Value *low = builder.CreateTrunc(entryZ8, i64, "z8.entry.trunc");
  llvm::Value *wide = builder.CreateAnd(
      low, llvm::ConstantInt::get(i64, 4294967295ULL), "z8.wide");
  llvm::Value *partLow = builder.CreateTrunc(part, i64, "z8.part.trunc");
  llvm::Value *shifted =
      builder.CreateShl(partLow, llvm::ConstantInt::get(i64, 32),
                        "z8.part.shl");
  llvm::Value *assembled =
      builder.CreateOr(wide, shifted, "z8.part.assembled");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  builder.CreateStore(assembled, slot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  llvm::APInt low64 = llvm::APInt::getLowBitsSet(256, 64);
  overrideRegisterSummaryMasks(*function, "z8",
                               readHighSlice ? low64 : zero, full, high192);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr,
                   "AArch64 d8 bit-assembled demand facts missing");
  const auto *z8Facts =
      facts != nullptr ? registerFacts(*facts, "z8") : nullptr;
  ok &= expect(z8Facts != nullptr,
               "AArch64 d8 bit-assembled z8 facts missing");
  if (z8Facts != nullptr) {
    if (!readHighSlice) {
      ok &= expect(z8Facts->EntryObserved.getBitWidth() == 256 &&
                       z8Facts->EntryObserved.isZero() &&
                       z8Facts->EntryDemanded.isZero(),
                   "bit-assembled d8 dead save polluted z8 observations");
    } else {
      llvm::APInt expectedObserved =
          llvm::APInt::getLowBitsSet(256, 32) |
          llvm::APInt::getLowBitsSet(256, 32).shl(64);
      ok &= expect(z8Facts->EntryObserved.getBitWidth() == 256 &&
                       z8Facts->EntryObserved == expectedObserved,
                   "lshr 64 d8 bit-assembled save observed the wrong bits");
      ok &= expect(
          !(z8Facts->EntryObserved &
            ~llvm::APInt::getLowBitsSet(256, 64)).isZero(),
          "lshr 64 d8 bit-assembled save was not conservatively rejected");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after AArch64 d8 bit test");
}

bool testAArch64D8BitAssembledSaveDemandMasks() {
  return runAArch64D8BitAssembledSaveDemandCase(
             /*readHighSlice=*/false, "demand-aarch64-d8-bit-assembled-dead",
             "aarch64_d8_bit_assembled_dead") &&
         runAArch64D8BitAssembledSaveDemandCase(
             /*readHighSlice=*/true, "demand-aarch64-d8-bit-assembled-high64",
             "aarch64_d8_bit_assembled_high64");
}

bool testWin64Xmm6SubRegDemandMasks() {
  return runWin64Xmm6DemandCase(SubRegDemandCase::DeadSave,
                                "demand-win64-xmm6-dead",
                                "win64_xmm6_demand_dead") &&
         runWin64Xmm6DemandCase(SubRegDemandCase::Observed,
                                "demand-win64-xmm6-observed",
                                "win64_xmm6_demand_observed") &&
         runWin64Xmm6DemandCase(SubRegDemandCase::LowClobber,
                                "demand-win64-xmm6-clobber",
                                "win64_xmm6_demand_clobber");
}

void attachAArch64CyclicCalleeSavedDemandAbi(llvm::Module &module,
                                             const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  for (unsigned index = 0; index < 8; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = "x" + std::to_string(index);
    abi.Inputs.push_back(input);
  }
  for (const char *name : {"x0", "x1"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 8;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    abi.Outputs.push_back(output);
  }
  for (const char *name : {"x23", "x24"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  for (const char *name : {"x0", "x1", "x8"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

enum class CyclicCalleeSavedDemandCase {
  LoopResave,
  PureCycleNoBase,
  MixedConstant,
  MixedRegister,
};

// 逃逸栈帧上的循环 callee-saved 保存/恢复链：
// - LoopResave 正例：store x23.entry -> frame+160，循环 phi 合并 x23.entry
//   与 reload 并写回 frame+160；协同归纳闭合后两条保存都被判为已证保留，
//   x23 不得进入 EntryObserved/EntryDemanded。
// - PureCycleNoBase 负例：环路无任何 entry(@x23) 值基例（select 的条件才
//   来自 x23.entry），纯环不得被当成已证保留，x23 必须被观察。
// - MixedConstant 负例：环路 PHI 混入常量 0，必须拒绝，x23 被观察。
// - MixedRegister 负例：环路 PHI 混入 x24.entry，必须拒绝，x23/x24 被观察。
bool runCyclicCalleeSavedDemandCase(CyclicCalleeSavedDemandCase mode,
                                    const char *moduleName,
                                    const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedDemandAbi(module,
                                          "__aarch64_cyclic_demand_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  llvm::GlobalVariable *x24 = createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  auto *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "cyclic_demand_escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);

  if (mode == CyclicCalleeSavedDemandCase::PureCycleNoBase) {
    llvm::IRBuilder<> entryBuilder(entry);
    entryBuilder.CreateRetVoid();
    // 不可达自环块：储存槽上的值图只剩 load/phi/select 环，没有任何
    // entry 寄存器基例；只有 select 的条件来自 x23.entry。
    llvm::IRBuilder<> loopBuilder(loop);
    llvm::PHINode *phi = loopBuilder.CreatePHI(i64, 1, "x23.phi");
    llvm::Value *condition = notdec::bin2llvm::createNativeRegisterBoundary(
        loopBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x23,
        i1, 1, 0, nullptr, "x23.cond");
    llvm::AllocaInst *frame = loopBuilder.CreateAlloca(
        llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
    loopBuilder.CreateCall(keep, {frame});
    llvm::Value *slot = loopBuilder.CreateInBoundsGEP(
        i8, frame, {loopBuilder.getInt64(160)}, "x23.slot");
    llvm::Value *reload =
        loopBuilder.CreateLoad(i64, slot, "x23.reload");
    phi->addIncoming(reload, loop);
    llvm::Value *selected =
        loopBuilder.CreateSelect(condition, phi, reload, "x23.selected");
    loopBuilder.CreateStore(selected, slot);
    llvm::Value *base =
        loopBuilder.CreatePtrToInt(frame, i64, "frame.base");
    llvm::Value *escaped = loopBuilder.CreateAdd(
        base, loopBuilder.getInt64(160), "frame.escape");
    loopBuilder.CreateCall(escapeSink, {escaped});
    loopBuilder.CreateBr(loop);
  } else {
    llvm::Value *entryX23 = nullptr;
    llvm::AllocaInst *frame = nullptr;
    llvm::Value *slot = nullptr;
    {
      llvm::IRBuilder<> builder(entry);
      entryX23 = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x23,
          i64, 64, 0, nullptr, "x23.entry");
      frame = builder.CreateAlloca(llvm::ArrayType::get(i8, 256), nullptr,
                                   "notdec_stack.native");
      builder.CreateCall(keep, {frame});
      slot = builder.CreateInBoundsGEP(i8, frame, {builder.getInt64(160)},
                                       "x23.slot");
      builder.CreateStore(entryX23, slot);
      llvm::Value *base =
          builder.CreatePtrToInt(frame, i64, "frame.base");
      llvm::Value *escaped =
          builder.CreateAdd(base, builder.getInt64(160), "frame.escape");
      builder.CreateCall(escapeSink, {escaped});
      builder.CreateBr(loop);
    }
    llvm::IRBuilder<> builder(loop);
    llvm::PHINode *phi = builder.CreatePHI(i64, 2, "x23.phi");
    if (mode == CyclicCalleeSavedDemandCase::MixedRegister) {
      llvm::Value *entryX24 = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x24,
          i64, 64, 0, nullptr, "x24.entry");
      phi->addIncoming(entryX23, entry);
      phi->addIncoming(entryX24, loop);
    } else {
      builder.CreateStore(phi, slot);
      llvm::Value *reload = builder.CreateLoad(i64, slot, "x23.reload");
      if (mode == CyclicCalleeSavedDemandCase::MixedConstant) {
        phi->addIncoming(entryX23, entry);
        phi->addIncoming(llvm::ConstantInt::get(i64, 0), loop);
      } else {
        phi->addIncoming(entryX23, entry);
        phi->addIncoming(reload, loop);
      }
    }
    if (mode == CyclicCalleeSavedDemandCase::MixedRegister) {
      builder.CreateStore(phi, slot);
      (void)builder.CreateLoad(i64, slot, "x23.reload");
    }
    builder.CreateBr(loop);
  }

  overrideRegisterSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr,
                   "cyclic callee-saved demand function facts missing");
  const auto *x23Facts =
      facts != nullptr ? registerFacts(*facts, "x23") : nullptr;
  ok &= expect(x23Facts != nullptr,
               "cyclic callee-saved x23 demand facts missing");
  if (x23Facts != nullptr) {
    if (mode == CyclicCalleeSavedDemandCase::LoopResave) {
      ok &= expect(x23Facts->EntryObserved.getBitWidth() == 64 &&
                       x23Facts->EntryObserved.isZero() &&
                       x23Facts->EntryDemanded.isZero(),
                   "cyclic callee-saved save/restore loop was not proven "
                   "preserved");
    } else {
      ok &= expect(!x23Facts->EntryObserved.isZero(),
                   "cyclic callee-saved negative case was mistakenly "
                   "accepted as preserved");
    }
  }
  if (mode == CyclicCalleeSavedDemandCase::MixedRegister && facts != nullptr) {
    const auto *x24Facts = registerFacts(*facts, "x24");
    ok &= expect(x24Facts != nullptr,
                 "cyclic callee-saved x24 demand facts missing");
    ok &= expect(x24Facts != nullptr && !x24Facts->EntryObserved.isZero(),
                 "mixed-register cyclic save was mistakenly accepted");
  }
  return ok &&
         verifyOk(module, "module failed verifier after cyclic demand test");
}

bool testCyclicCalleeSavedSaveClosureDemand() {
  return runCyclicCalleeSavedDemandCase(
             CyclicCalleeSavedDemandCase::LoopResave,
             "demand-cyclic-loop-resave", "cyclic_loop_resave") &&
         runCyclicCalleeSavedDemandCase(
             CyclicCalleeSavedDemandCase::PureCycleNoBase,
             "demand-cyclic-pure-cycle", "cyclic_pure_cycle") &&
         runCyclicCalleeSavedDemandCase(
             CyclicCalleeSavedDemandCase::MixedConstant,
             "demand-cyclic-mixed-constant", "cyclic_mixed_constant") &&
         runCyclicCalleeSavedDemandCase(
             CyclicCalleeSavedDemandCase::MixedRegister,
             "demand-cyclic-mixed-register", "cyclic_mixed_register");
}

// 负例：入口 i256 @z8 直接进入循环 PHI，循环体上的 lshr 64 + trunc 存
// 逃逸帧槽。单调反向 Worklist 推进观察宽度到固定点后会要求观察
// z8[127:64]，超出 d8 低 64 位 UnaffectedMask，必须按位掩码校验拒绝，
// 不得把保存误证为 preserved callee-saved；z8 仍需保留入口需求。
bool testAArch64D8LoopLshrRejectsPreservedDemand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-aarch64-d8-loop-lshr-reject", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SubRegDemandAbi(module, "__aarch64_d8_demand_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  auto *loopCondition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "d8_loop_lshr_condition");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "d8_loop_lshr_escape_sink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "aarch64_d8_loop_lshr_reject",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *entryZ8 = notdec::bin2llvm::createNativeRegisterBoundary(
      entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, z8,
      zType, 256, 0, nullptr, "z8.entry");
  llvm::AllocaInst *frame =
      entryBuilder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                                "notdec_stack.native");
  entryBuilder.CreateCall(keep, {frame});
  llvm::Value *slot = entryBuilder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  llvm::Value *base =
      entryBuilder.CreatePtrToInt(frame, i64, "frame.base");
  entryBuilder.CreateCall(escapeSink, {base});
  entryBuilder.CreateBr(loop);

  llvm::IRBuilder<> loopBuilder(loop);
  llvm::PHINode *phi =
      loopBuilder.CreatePHI(zType, 2, "z8.loop.phi");
  llvm::Value *shifted = loopBuilder.CreateLShr(
      phi, llvm::ConstantInt::get(zType, 64), "z8.loop.phi.shr");
  llvm::Value *stored =
      loopBuilder.CreateTrunc(shifted, i64, "z8.loop.shifted.low");
  loopBuilder.CreateStore(stored, slot);
  phi->addIncoming(entryZ8, entry);
  phi->addIncoming(shifted, loop);
  llvm::Value *take =
      loopBuilder.CreateLoad(i1, loopCondition, "loop.take");
  loopBuilder.CreateCondBr(take, exit, loop);
  llvm::IRBuilder<> exitBuilder(exit);
  exitBuilder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  overrideRegisterSummaryMasks(*function, "z8", zero, full, high192);
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts =
      functionFacts(summary, "aarch64_d8_loop_lshr_reject");
  const auto *z8Facts =
      facts != nullptr ? registerFacts(*facts, "z8") : nullptr;
  bool ok = expect(facts != nullptr,
                   "d8 loop lshr function facts missing");
  ok &= expect(z8Facts != nullptr, "d8 loop lshr z8 facts missing");
  ok &= expect(z8Facts != nullptr && !z8Facts->EntryObserved.isZero(),
               "cyclic lshr 64 d8 save was mistakenly accepted as preserved");
  return ok &&
         verifyOk(module, "module failed verifier after loop lshr test");
}

// 负例：and (entry @z8), 0 的常量掩码为 0，必须直接拒绝该环/叶证明，
// 不能把 0 当作“无观察位上限”从而接受保存为 preserved callee-saved。
// 用 or 与 entry 值合并只是为了让“保存被保留”体现在 z8 的入口观察位上。
bool testAArch64D8ZeroAndRejectsPreservedDemand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-aarch64-d8-zero-and-reject", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SubRegDemandAbi(module, "__aarch64_d8_demand_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *z8 =
      createRegisterGlobal(module, "z8", zType, 0x5100, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "d8_zero_and_escape_sink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "aarch64_d8_zero_and_reject",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryZ8 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, z8, i64,
      64, 0, nullptr, "z8.entry");
  llvm::Value *zeroed = builder.CreateAnd(
      entryZ8, llvm::ConstantInt::get(i64, 0), "z8.entry.zeroed");
  llvm::Value *observed = builder.CreateOr(zeroed, entryZ8, "z8.entry.or");
  llvm::AllocaInst *frame =
      builder.CreateAlloca(llvm::ArrayType::get(i8, 64), nullptr,
                           "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, llvm::ConstantInt::get(i64, 16), "saved.d8.slot");
  builder.CreateStore(observed, slot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  builder.CreateCall(escapeSink, {base});
  builder.CreateRetVoid();

  llvm::APInt full = llvm::APInt::getAllOnes(256);
  llvm::APInt zero(256, 0);
  llvm::APInt high192 = llvm::APInt::getHighBitsSet(256, 192);
  overrideRegisterSummaryMasks(*function, "z8", zero, full, high192);
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts =
      functionFacts(summary, "aarch64_d8_zero_and_reject");
  const auto *z8Facts =
      facts != nullptr ? registerFacts(*facts, "z8") : nullptr;
  bool ok = expect(facts != nullptr,
                   "d8 zero-and function facts missing");
  ok &= expect(z8Facts != nullptr, "d8 zero-and z8 facts missing");
  ok &= expect(z8Facts != nullptr && !z8Facts->EntryObserved.isZero(),
               "and-zero d8 save was mistakenly accepted as preserved");
  return ok &&
         verifyOk(module, "module failed verifier after zero-and test");
}

void attachWin64ShadowDemandAbi(llvm::Module &module,
                                const char *prototypeName) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = prototypeName;
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  abi.StackShift = 8;
  for (const char *name : {"RCX", "RDX", "R8", "R9"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name;
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);
  for (const char *name : {"RBX"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name;
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 正例：函数同时有 notdec_stack.native 与影子桶 notdec_stack.shadow.8。
// Win64 的 entry_sp+8 槽位恰好是 shadow.8 的 alloca offset 0；调用点栈实参
// 应通过 entrySlotToNativeFrameKey 映射到 shadow.8，而不是落到 native 的
// 越界偏移 (frameSize + 8) 后误判为 Unknown。
bool testWin64ShadowEntrySlotMapsToShadowAlloca() {
  llvm::LLVMContext context;
  llvm::Module module("demand-win64-shadow-entry-slot", context);
  module.setDataLayout("e-p:64:64");
  attachWin64ShadowDemandAbi(module, "__win64_shadow_demand_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  llvm::GlobalVariable *rsp = createRegisterGlobal(module, "RSP");
  (void)rsp;
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "win64_shadow_unknown_target", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "win64_shadow_entry_slot_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  (void)builder.CreateAlloca(
      llvm::ArrayType::get(i8, 32), nullptr, "notdec_stack.native");
  llvm::AllocaInst *shadow8 = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 8), nullptr, "notdec_stack.shadow.8");
  llvm::LoadInst *entryRbx = builder.CreateLoad(i64, rbx, "rbx.entry");
  entryRbx->setMetadata("notdec.register.access",
                        registerAccessMetadata(context, "RBX"));
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, shadow8, llvm::ConstantInt::get(i64, 0), "shadow8.slot");
  builder.CreateStore(entryRbx, slot);
  llvm::CallInst *call = builder.CreateCall(voidType, external);
  call->setTailCallKind(llvm::CallInst::TCK_Tail);
  builder.CreateRetVoid();

  std::optional<notdec::bin2llvm::StackSlotKey> mapped =
      notdec::bin2llvm::entrySlotToNativeFrameKey(
          *function, notdec::bin2llvm::StackSlotKey{nullptr, 8});
  bool ok = expect(mapped.has_value(),
                   "Win64 entry_sp+8 slot did not map to any frame key");
  ok &= expect(mapped.has_value() && mapped->Base == shadow8 &&
                   mapped->Offset == 0,
               "Win64 entry_sp+8 slot did not map to notdec_stack.shadow.8");
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  return ok &&
         verifyOk(module, "module failed verifier after Win64 shadow test");
}

// 40 层（每层两个 select）共享子值的菱形 DAG：旧 DFS 因 depth>32 /
// visitedSteps>=512 拒绝，且无缓存时会随共享节点指数爆炸。单调反向
// Worklist 应在毫秒级完成，并证明整条菱形链只来自唯一 preserved x23。
llvm::Value *buildDeepSelectDiamondDag(
    llvm::IRBuilder<> &builder, llvm::Value *baseA, llvm::Value *baseB,
    const std::vector<llvm::GlobalVariable *> &conditions,
    unsigned layers) {
  llvm::Value *currentA = baseA;
  llvm::Value *currentB = baseB;
  for (unsigned layer = 0; layer < layers; ++layer) {
    llvm::GlobalVariable *condGlobalA = conditions[2 * layer];
    llvm::GlobalVariable *condGlobalB = conditions[2 * layer + 1];
    llvm::Value *condA = builder.CreateLoad(
        condGlobalA->getValueType(), condGlobalA, "diamond.cond.a");
    llvm::Value *condB = builder.CreateLoad(
        condGlobalB->getValueType(), condGlobalB, "diamond.cond.b");
    llvm::Value *nextA =
        builder.CreateSelect(condA, currentA, currentB, "diamond.a");
    llvm::Value *nextB =
        builder.CreateSelect(condB, currentB, currentA, "diamond.b");
    currentA = nextA;
    currentB = nextB;
  }
  return currentA;
}

bool testDeepDiamondCalleeSavedSaveDemand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-deep-diamond-callee-saved", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedDemandAbi(module,
                                          "__aarch64_deep_diamond_demand_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  (void)createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  auto *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      "deep_diamond_demand_escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "deep_diamond_callee_saved_save",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *entryX23 = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x23, i64,
      64, 0, nullptr, "x23.entry");
  llvm::Value *low32 = builder.CreateTrunc(entryX23, i32, "x23.low32");
  llvm::Value *lowWide = builder.CreateZExt(low32, i64, "x23.low64");
  std::vector<llvm::GlobalVariable *> conditions;
  for (unsigned index = 0; index < 80; ++index) {
    conditions.push_back(new llvm::GlobalVariable(
        module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "deep_diamond_demand_cond_" + std::to_string(index)));
  }
  llvm::Value *diamond =
      buildDeepSelectDiamondDag(builder, entryX23, lowWide, conditions, 40);
  llvm::AllocaInst *frame = builder.CreateAlloca(
      llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
  builder.CreateCall(keep, {frame});
  llvm::Value *slot = builder.CreateInBoundsGEP(
      i8, frame, {builder.getInt64(160)}, "x23.slot");
  builder.CreateStore(diamond, slot);
  llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
  llvm::Value *escaped =
      builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
  builder.CreateCall(escapeSink, {escaped});
  builder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto start = std::chrono::steady_clock::now();
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto elapsedMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();

  const auto *facts = functionFacts(summary, "deep_diamond_callee_saved_save");
  bool ok = expect(facts != nullptr,
                   "deep diamond callee-saved function facts missing");
  const auto *x23Facts = facts != nullptr ? registerFacts(*facts, "x23")
                                          : nullptr;
  ok &= expect(x23Facts != nullptr,
               "deep diamond callee-saved x23 facts missing");
  if (x23Facts != nullptr) {
    ok &= expect(x23Facts->EntryObserved.getBitWidth() == 64 &&
                     x23Facts->EntryObserved.isZero() &&
                     x23Facts->EntryDemanded.isZero(),
                 "deep diamond callee-saved save was not proven preserved");
  }
  ok &= expect(elapsedMs < 1000,
               "deep diamond callee-saved proof took too long (expected ms)");
  return ok && verifyOk(
                   module,
                   "module failed verifier after deep diamond demand test");
}

// 负例：主链有真实基例 entry(@x23)，但 select 的另一分支旁挂一个只由
// load/store 自环组成、没有任何基例支撑的纯环。良基性 BFS 必须发现该纯环
// 节点无法从基例到达并拒绝整条证明，x23 仍需进入入口观察位。
bool testUnfoundedPureCycleCalleeSavedSaveDemand() {
  llvm::LLVMContext context;
  llvm::Module module("demand-unfounded-pure-cycle", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64CyclicCalleeSavedDemandAbi(
      module, "__aarch64_unfounded_cycle_demand_test");
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *x23 = createRegisterGlobal(module, "x23");
  (void)createRegisterGlobal(module, "x24");
  (void)createRegisterGlobal(module, "sp");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unfounded_cycle_condition");
  auto *escapeSink = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64}, false),
      llvm::GlobalValue::ExternalLinkage,
      "unfounded_cycle_demand_escape_sink", module);
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "unfounded_cycle_callee_saved_save",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  {
    llvm::IRBuilder<> entryBuilder(entry);
    entryBuilder.CreateRetVoid();
  }
  {
    // 与旧 PureCycleNoBase 相同，自环块不可达但指令仍会被 Phase 2 扫描；
    // 这里把它整体放在自环块内以满足支配关系。
    llvm::IRBuilder<> builder(loop);
    llvm::Value *entryX23 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x23, i64,
        64, 0, nullptr, "x23.entry");
    llvm::AllocaInst *frame = builder.CreateAlloca(
        llvm::ArrayType::get(i8, 256), nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *slotA = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(160)}, "x23.slot");
    llvm::Value *slotB = builder.CreateInBoundsGEP(
        i8, frame, {builder.getInt64(168)}, "cycle.slot");
    llvm::Value *reloadB = builder.CreateLoad(i64, slotB, "cycle.reload");
    llvm::Value *cond =
        builder.CreateLoad(i1, condition, "cycle.cond");
    llvm::Value *selected = builder.CreateSelect(
        cond, entryX23, reloadB, "mixed.cycle.select");
    builder.CreateStore(selected, slotA);
    builder.CreateStore(reloadB, slotB);
    llvm::Value *base = builder.CreatePtrToInt(frame, i64, "frame.base");
    llvm::Value *escaped =
        builder.CreateAdd(base, builder.getInt64(16), "frame.escape");
    builder.CreateCall(escapeSink, {escaped});
    builder.CreateBr(loop);
  }

  overrideRegisterSummaryMasks(*function, "x23", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));
  overrideRegisterSummaryMasks(*function, "x24", llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64), llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *facts = functionFacts(summary, "unfounded_cycle_callee_saved_save");
  bool ok = expect(facts != nullptr,
                   "unfounded cycle callee-saved facts missing");
  const auto *x23Facts = facts != nullptr ? registerFacts(*facts, "x23")
                                          : nullptr;
  ok &= expect(x23Facts != nullptr,
               "unfounded cycle callee-saved x23 facts missing");
  ok &= expect(x23Facts != nullptr && !x23Facts->EntryObserved.isZero(),
               "unfounded side pure cycle was mistakenly accepted as preserved");
  return ok && verifyOk(
                   module,
                   "module failed verifier after unfounded cycle demand test");
}

// AArch64 的 q0/z0 是 128 位浮点输出槽（metaType=float, maxsize=16）。
// 未知外部/间接调用的返回槽按调用点实际观察位选择类型：
//   - z0[0:64)  -> double
//   - z0[0:128) -> i128（高 64 位完整保留）
//   - x0        -> i64（整型主输出与浮点输出互斥，不得误选 z0）
// 三种情况都不得留下对应输出寄存器的残留读。
enum class AArch64IndirectReturnMode {
  Double64,
  I128,
  IntegerX0,
};

bool runAArch64IndirectReturnSlotCase(AArch64IndirectReturnMode mode,
                                      const char *moduleName,
                                      const char *callerName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SubRegDemandAbi(module, "__aarch64_float_return_slot_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::IntegerType::get(context, 128);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  llvm::GlobalVariable *z0 =
      createRegisterGlobal(module, "z0", zType, 0x5000, 32);
  llvm::GlobalVariable *x0 =
      createRegisterGlobal(module, "x0", i64, 0x4000, 8);
  llvm::Type *sinkType = mode == AArch64IndirectReturnMode::Double64
                             ? llvm::Type::getInt1Ty(context)
                             : (mode == AArch64IndirectReturnMode::I128 ? i128
                                                                        : i64);
  auto *sink = new llvm::GlobalVariable(
      module, sinkType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_indirect_return_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "external_indirect_callee",
      module);
  auto *fnptr = new llvm::GlobalVariable(
      module, llvm::PointerType::get(context, 0), false,
      llvm::GlobalValue::InternalLinkage, external, "indirect_target");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, callerName, module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *target = builder.CreateLoad(fnptr->getValueType(), fnptr,
                                           "indirect.target");
  builder.CreateCall(voidType, target);
  if (mode == AArch64IndirectReturnMode::Double64) {
    // 只观察 z0[0:64)：作为 double 参与 fcmp，丢弃高 192 位。
    llvm::Value *z0Value = loadRegister(builder, z0, "z0", "z0.returned", 32);
    llvm::Value *lowBits = builder.CreateTrunc(z0Value, i64, "z0.low64");
    llvm::Value *asDouble =
        builder.CreateBitCast(lowBits, doubleType, "z0.double");
    llvm::Value *compared =
        builder.CreateFCmpOEQ(asDouble, asDouble, "z0.compare");
    builder.CreateStore(compared, sink);
  } else if (mode == AArch64IndirectReturnMode::I128) {
    // 观察 z0[0:128)：整段 128 位返回给 i128 sink，高 64 位不得丢失。
    llvm::Value *z0Value = loadRegister(builder, z0, "z0", "z0.returned", 32);
    llvm::Value *low128 = builder.CreateTrunc(z0Value, i128, "z0.low128");
    builder.CreateStore(low128, sink);
  } else {
    llvm::Value *returned = loadRegister(builder, x0, "x0", "x0.returned");
    builder.CreateStore(returned, sink);
  }
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "AArch64 indirect return slot left boundary nodes");
  caller = module.getFunction(callerName);
  z0 = module.getGlobalVariable("z0");
  x0 = module.getGlobalVariable("x0");
  sink = module.getGlobalVariable("aarch64_indirect_return_sink");
  ok &= expect(caller != nullptr, "AArch64 indirect return caller is missing");
  if (caller == nullptr) {
    return false;
  }
  auto forbidResidualRegisterRead = [&](llvm::GlobalVariable *reg,
                                        const char *regName) {
    if (reg == nullptr) {
      return;
    }
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      for (const llvm::Use &use : inst.operands()) {
        std::string message =
            std::string("AArch64 indirect return kept a direct @") +
            regName + " reference";
        ok &= expect(use.get() != reg, message.c_str());
      }
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
                partial =
                    notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
          std::string message =
              std::string("AArch64 indirect return kept an @") + regName +
              " partial read";
          ok &= expect(partial->Global != reg, message.c_str());
        }
      }
    }
  };
  forbidResidualRegisterRead(z0, "z0");
  if (mode == AArch64IndirectReturnMode::IntegerX0) {
    forbidResidualRegisterRead(x0, "x0");
  }

  llvm::CallBase *typedCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getCalledFunction() == nullptr &&
          !notdec::bin2llvm::parseNativeRegisterBoundary(*call).has_value()) {
        typedCall = const_cast<llvm::CallBase *>(call);
      }
    }
  }
  ok &= expect(typedCall != nullptr, "indirect call disappeared");
  if (typedCall != nullptr) {
    if (mode == AArch64IndirectReturnMode::Double64) {
      ok &= expect(typedCall->getType()->isDoubleTy(),
                   "AArch64 q0/z0 indirect call did not return double");
    } else if (mode == AArch64IndirectReturnMode::I128) {
      ok &= expect(typedCall->getType()->isIntegerTy(128),
                   "AArch64 z0[0:128) indirect call did not return i128");
      bool storedFullI128 = false;
      for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
        const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr ||
            store->getPointerOperand()->stripPointerCasts() != sink) {
          continue;
        }
        if (store->getValueOperand()->getType() == i128 &&
            store->getValueOperand() == typedCall) {
          storedFullI128 = true;
        }
      }
      ok &= expect(
          storedFullI128,
          "AArch64 z0[0:128) return did not preserve full i128 value");
    } else {
      ok &= expect(typedCall->getType()->isIntegerTy(64),
                   "AArch64 x0 indirect call did not return i64");
      ok &= expect(!typedCall->getType()->isDoubleTy(),
                   "AArch64 integer-only indirect call mistakenly chose z0");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after AArch64 return slot test");
}

bool testAArch64IndirectCallReturnSlots() {
  bool ok = runAArch64IndirectReturnSlotCase(
      AArch64IndirectReturnMode::Double64,
      "demand-aarch64-indirect-float-return",
      "aarch64_indirect_float_return_caller");
  ok &= runAArch64IndirectReturnSlotCase(
      AArch64IndirectReturnMode::I128, "demand-aarch64-indirect-i128-return",
      "aarch64_indirect_i128_return_caller");
  ok &= runAArch64IndirectReturnSlotCase(
      AArch64IndirectReturnMode::IntegerX0,
      "demand-aarch64-indirect-int-return",
      "aarch64_indirect_int_return_caller");
  return ok;
}

// AArch64 AAPCS64 的 long double 是 128 位 binary128，返回槽在 q0/z0[0:128)。
// @strtold 的默认原型 TypedReturn = LongDouble：接口重建必须把它重建成返回
// i128 的声明，并让 z0[0:128) 的观察值直接来自调用返回值，不得残留 @z0 读。
bool testAArch64LongDoubleExternalReturnSlot() {
  llvm::LLVMContext context;
  llvm::Module module("demand-aarch64-long-double-external-return", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SubRegDemandAbi(module, "__aarch64_long_double_return_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::IntegerType::get(context, 128);
  auto *zType = llvm::IntegerType::get(context, 256);
  llvm::GlobalVariable *z0 =
      createRegisterGlobal(module, "z0", zType, 0x5000, 32);
  llvm::GlobalVariable *x0 = createRegisterGlobal(module, "x0");
  llvm::GlobalVariable *x1 = createRegisterGlobal(module, "x1");
  auto *sink = new llvm::GlobalVariable(
      module, i128, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_strtold_return_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *strtold = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "strtold", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "aarch64_strtold_return_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, x0, llvm::ConstantInt::get(i64, 0x1000), "x0");
  storeRegister(builder, x1, llvm::ConstantInt::get(i64, 0x2000), "x1");
  builder.CreateCall(strtold);
  // 观察 z0[0:128)：作为 long double 返回槽的完整 128 位值写入内存。
  llvm::Value *z0Value = loadRegister(builder, z0, "z0", "z0.returned", 32);
  llvm::Value *low128 = builder.CreateTrunc(z0Value, i128, "z0.low128");
  builder.CreateStore(low128, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  bool ok = expect(summary.RemainingBoundaryNodes == 0,
                   "AArch64 long double return left boundary nodes");
  strtold = module.getFunction("strtold");
  caller = module.getFunction("aarch64_strtold_return_caller");
  z0 = module.getGlobalVariable("z0");
  sink = module.getGlobalVariable("aarch64_strtold_return_sink");
  ok &= expect(strtold != nullptr, "strtold declaration is missing");
  ok &= expect(caller != nullptr, "AArch64 long double caller is missing");
  if (strtold != nullptr) {
    ok &= expect(strtold->getReturnType()->isIntegerTy(128),
                 "AArch64 @strtold was not rebuilt to return i128");
    ok &= expect(strtold->arg_size() == 2,
                 "AArch64 @strtold did not keep its two arguments");
  }
  if (caller != nullptr) {
    llvm::CallBase *strtoldCall = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      for (const llvm::Use &use : inst.operands()) {
        ok &= expect(use.get() != z0,
                     "AArch64 long double return kept a direct @z0 reference");
      }
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
                partial =
                    notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
          ok &= expect(partial->Global != z0,
                       "AArch64 long double return kept an @z0 partial read");
        }
        if (call->getCalledFunction() == strtold) {
          strtoldCall = const_cast<llvm::CallBase *>(call);
        }
      }
    }
    ok &= expect(strtoldCall != nullptr, "AArch64 @strtold call disappeared");
    if (strtoldCall != nullptr) {
      ok &= expect(strtoldCall->getType()->isIntegerTy(128),
                   "AArch64 @strtold call did not return i128");
    }
    bool storedI128 = false;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store != nullptr &&
          store->getPointerOperand()->stripPointerCasts() == sink &&
          store->getValueOperand()->getType() == i128) {
        storedI128 = true;
      }
    }
    ok &= expect(storedI128,
                 "AArch64 long double return was not stored as i128");
    if (strtold != nullptr) {
      ok &= expect(!llvm::verifyFunction(*strtold, &llvm::errs()),
                   "AArch64 @strtold failed function verifier");
    }
    ok &= expect(!llvm::verifyFunction(*caller, &llvm::errs()),
                 "AArch64 long double caller failed function verifier");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 long double return test");
}

// 把入口寄存器写入硬件浮点控制/状态寄存器（notdec.sysreg.write.*）：
// 写 intrinsic 不是可分析调用，但其值实参是执行时不可忽略的观察点，
// 入口寄存器必须进入 EntryDemanded，不能因为调用不可分析而丢参。
bool testFloatingPointControlRegisterWriteDemandsEntry() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("demand-sysreg-fpcr", context);
    notdec::bin2llvm::NativeAbiSpec abi;
    abi.PrototypeName = "__demand_sysreg_aarch64";
    abi.StackPointerRegister = "sp";
    abi.StackPointerSpace = "register";
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = "x0";
    abi.Inputs.push_back(input);
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 8;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = "x0";
    abi.Outputs.push_back(output);
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = "x0";
    abi.Effects.push_back(killed);
    notdec::bin2llvm::attachNativeAbiMetadata(module, abi);

    auto *i64Type = llvm::Type::getInt64Ty(context);
    llvm::GlobalVariable *x0 = createRegisterGlobal(module, "x0");
    llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, "write_fpcr_x0", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *value = loadRegister(builder, x0, "x0", "x0.value");
    storeRegister(builder, fpcr, value, "fpcr");
    builder.CreateRetVoid();

    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
    notdec::bin2llvm::NativeRegisterDemandOptions options;
    notdec::bin2llvm::NativeRegisterDemandSummary summary =
        notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
    const auto *facts = functionFacts(summary, "write_fpcr_x0");
    ok &= expect(facts != nullptr, "write_fpcr_x0 demand facts missing");
    if (facts != nullptr) {
      const auto *x0Facts = registerFacts(*facts, "x0");
      ok &= expect(x0Facts != nullptr, "write_fpcr_x0 x0 facts missing");
      ok &= expect(x0Facts != nullptr &&
                       maskEquals(x0Facts->EntryDemanded, 64, ~0ULL),
                   "x0 passed to notdec.sysreg.write.fpcr was not demanded");
    }
    ok &= expect(module.getGlobalVariable("fpcr") == nullptr,
                 "fpcr global survived local SSA");
    ok &= verifyOk(module,
                   "module failed verifier after fpcr write demand test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("demand-sysreg-mxcsr", context);
    attachTestAbi(module);
    auto *i32Type = llvm::Type::getInt32Ty(context);
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *mxcsr =
        createRegisterGlobal(module, "MXCSR", i32Type, 0, 4);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, "write_mxcsr_rdi",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *wide = loadRegister(builder, rdi, "RDI", "rdi.value");
    llvm::Value *narrow = builder.CreateTrunc(wide, i32Type, "mxcsr.value");
    storeRegister(builder, mxcsr, narrow, "MXCSR", 4);
    builder.CreateRetVoid();

    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
    notdec::bin2llvm::NativeRegisterDemandOptions options;
    notdec::bin2llvm::NativeRegisterDemandSummary summary =
        notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
    const auto *facts = functionFacts(summary, "write_mxcsr_rdi");
    ok &= expect(facts != nullptr, "write_mxcsr_rdi demand facts missing");
    if (facts != nullptr) {
      const auto *rdiFacts = registerFacts(*facts, "RDI");
      ok &= expect(rdiFacts != nullptr, "write_mxcsr_rdi RDI facts missing");
      ok &= expect(
          rdiFacts != nullptr &&
              maskEquals(rdiFacts->EntryDemanded, 64, 0xffffffffULL),
          "RDI low 32 bits passed to notdec.sysreg.write.mxcsr were not "
          "demanded");
    }
    ok &= expect(module.getGlobalVariable("MXCSR") == nullptr,
                 "MXCSR global survived local SSA");
    ok &= verifyOk(module,
                   "module failed verifier after MXCSR write demand test");
  }
  return ok;
}

// Tier 2 非 ABI 返回槽：内部 callee 仅在一条分支写 R9，另一条分支保留入口
// 值（MayBeEntry(@R9)!=0）。即使 caller 对 call_out 有直接 Hard 语义观察，
// 也不能注入 callee LiveOut，必须落为 caller 侧 BoundaryRead。
bool testTier2NonAbiPartialPathMayBeEntryBlockedFromLiveOut() {
  llvm::LLVMContext context;
  llvm::Module module("demand-tier2-nonabi-partial-path", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tier2_partial_sink");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tier2_partial_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_partial_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *write =
        llvm::BasicBlock::Create(context, "write", callee);
    llvm::BasicBlock *keep =
        llvm::BasicBlock::Create(context, "keep", callee);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9,
        i64, 64, 0, nullptr, "R9.entry");
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, write, keep);
    llvm::IRBuilder<> writeBuilder(write);
    notdec::bin2llvm::createNativeRegisterBoundary(
        writeBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9,
        i64, 64, 0, llvm::ConstantInt::get(i64, 7), "R9.exit.write");
    writeBuilder.CreateRetVoid();
    llvm::IRBuilder<> keepBuilder(keep);
    notdec::bin2llvm::createNativeRegisterBoundary(
        keepBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9,
        i64, 64, 0, entryR9, "R9.exit.keep");
    keepBuilder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "R9", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_partial_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    llvm::Value *observedR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r9,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "R9.call_out.callee", 1);
    builder.CreateStore(observedR9, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *calleeFacts = functionFacts(summary, "tier2_partial_callee");
  const auto *callerFacts = functionFacts(summary, "tier2_partial_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "tier2 partial-path facts missing");
  const auto *calleeR9 =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "R9") : nullptr;
  const auto *callerR9 =
      callerFacts != nullptr ? registerFacts(*callerFacts, "R9") : nullptr;
  ok &= expect(calleeR9 != nullptr && calleeR9->LiveOut.isZero(),
               "partial-path MayBeEntry R9 was injected into callee LiveOut");
  ok &= expect(callerR9 != nullptr &&
                   maskEquals(callerR9->BoundaryRead, 64, ~0ULL),
               "blocked partial-path R9 did not become a caller boundary "
               "read");
  const auto *calleeShape = functionShape(summary, "tier2_partial_callee");
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ReturnWidths.count("R9") == 0,
               "partial-path callee grew a dead R9 return field");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after tier2 partial-path test");
}

// Tier 2 非 ABI 返回槽链式禁止：caller 对 mid 的 R9 有 Hard 观察，mid 的
// exit 来自 leaf 的 call_out；mid 的 Tier 2 exit 只有 Soft 传播，不得向
// leaf 继续注入非 ABI LiveOut。
bool testTier2NonAbiChainDoesNotPropagateThroughMiddleCallee() {
  llvm::LLVMContext context;
  llvm::Module module("demand-tier2-nonabi-chain", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "tier2_chain_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *leaf = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_chain_leaf",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", leaf));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "R9.exit.leaf");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*leaf, "R9", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *mid = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_chain_mid", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", mid));
    llvm::CallInst *leafCall = builder.CreateCall(leaf);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*leafCall, 1);
    llvm::Value *leafR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r9,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "R9.call_out.leaf", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9, i64,
        64, 0, leafR9, "R9.exit.mid");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*mid, "R9", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_chain_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *midCall = builder.CreateCall(mid);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*midCall, 1);
    llvm::Value *observedR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r9,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "R9.call_out.mid", 1);
    builder.CreateStore(observedR9, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *midFacts = functionFacts(summary, "tier2_chain_mid");
  const auto *leafFacts = functionFacts(summary, "tier2_chain_leaf");
  bool ok = expect(midFacts != nullptr && leafFacts != nullptr,
                   "tier2 chain facts missing");
  const auto *midR9 =
      midFacts != nullptr ? registerFacts(*midFacts, "R9") : nullptr;
  const auto *leafR9 =
      leafFacts != nullptr ? registerFacts(*leafFacts, "R9") : nullptr;
  ok &= expect(midR9 != nullptr && !midR9->LiveOut.isZero(),
               "caller hard observation did not admit mid R9 return slot");
  ok &= expect(leafR9 == nullptr || leafR9->LiveOut.isZero(),
               "Tier 2 soft exit chain injected non-ABI R9 into leaf LiveOut");
  ok &= expect(midR9 != nullptr &&
                   maskEquals(midR9->BoundaryRead, 64, ~0ULL),
               "chained leaf R9 was not blocked as a mid boundary read");
  const auto *leafShape = functionShape(summary, "tier2_chain_leaf");
  ok &= expect(leafShape != nullptr &&
                   leafShape->ReturnWidths.count("R9") == 0,
               "chained leaf grew a dead R9 return field");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after tier2 chain test");
}

// Tier 2 非 ABI 返回槽：caller 只把 callee 的 R9 喂给间接调用的 call_in
// （启发式 Soft 观察），callee 不得因此长出 R9 返回槽。
bool testTier2NonAbiSoftIndirectCallInDoesNotCreateReturnSlot() {
  llvm::LLVMContext context;
  llvm::Module module("demand-tier2-nonabi-soft-indirect", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_soft_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "R9.exit.callee");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "R9", llvm::APInt(64, 0),
                               llvm::APInt(64, 0),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "tier2_soft_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    llvm::Value *calleeR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r9,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "R9.call_out.callee", 1);
    llvm::CallInst *indirectCall = builder.CreateCall(
        voidType, llvm::ConstantPointerNull::get(builder.getPtrTy()));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 2);
    llvm::IRBuilder<> callInBuilder(indirectCall);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r9,
        i64, 64, 0, calleeR9, "R9.call_in.indirect", 2);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *calleeFacts = functionFacts(summary, "tier2_soft_callee");
  const auto *callerFacts = functionFacts(summary, "tier2_soft_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "tier2 soft indirect-call facts missing");
  const auto *calleeR9 =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "R9") : nullptr;
  const auto *callerR9 =
      callerFacts != nullptr ? registerFacts(*callerFacts, "R9") : nullptr;
  ok &= expect(calleeR9 == nullptr || calleeR9->LiveOut.isZero(),
               "soft indirect call_in created a non-ABI R9 return slot");
  ok &= expect(callerR9 != nullptr && !callerR9->BoundaryRead.isZero(),
               "soft indirect call_in R9 observation did not stay a caller "
               "boundary read");
  const auto *calleeShape = functionShape(summary, "tier2_soft_callee");
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ReturnWidths.count("R9") == 0,
               "soft indirect call_in callee grew a dead R9 return field");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after tier2 soft indirect test");
}

void attachZmm01FloatDemandAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__zmm01_float_demand_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  auto addFloat = [&](const std::string &name, bool input, bool output) {
    notdec::bin2llvm::NativeAbiParamEntry entry;
    entry.MinSize = 4;
    entry.MaxSize = 8;
    entry.MetaType = "float";
    entry.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    entry.Storage.Name = name;
    entry.Storage.Space = "register";
    if (input) {
      abi.Inputs.push_back(entry);
    }
    if (output) {
      abi.Outputs.push_back(entry);
    }
  };
  addFloat("XMM0_Qa", true, true);
  addFloat("XMM1_Qa", true, true);
  for (const char *name : {"XMM0", "XMM1"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    killed.Storage.Space = "register";
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 间接调用 call_in 的 Soft 观察沿 ABI 输入 ZMM1 回到 caller 时不得被
// 洗白成 Hard，因而不能驱动前序内部 producer 长出 ZMM1 返回槽。
bool testSoftEntryDemandDoesNotLaunderToHardThroughAbiInput() {
  llvm::LLVMContext context;
  llvm::Module module("demand-soft-entry-no-launder", context);
  module.setDataLayout("e-p:64:64");
  attachZmm01FloatDemandAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm1 =
      createRegisterGlobal(module, "ZMM1", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::APInt full = llvm::APInt::getAllOnes(512);
  llvm::APInt zero(512, 0);

  llvm::Function *producer = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "soft_launder_producer",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", producer));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm1, i64,
        64, 0, llvm::ConstantInt::get(i64, 0), "ZMM1.exit.producer");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*producer, "ZMM1", zero, full, full);

  llvm::Function *consumer = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "soft_launder_consumer",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", consumer));
    llvm::Value *entryZmm1 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, zmm1, i64,
        64, 0, nullptr, "ZMM1.entry.consumer");
    llvm::CallInst *indirect = builder.CreateCall(
        voidType, llvm::ConstantPointerNull::get(builder.getPtrTy()));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirect, 1);
    llvm::IRBuilder<> callInBuilder(indirect);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
        zmm1, i64, 64, 0, entryZmm1, "ZMM1.call_in.indirect", 1);
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*consumer, "ZMM1", full, zero, zero);

  llvm::Function *outer = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "soft_launder_outer",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", outer));
    llvm::CallInst *producerCall = builder.CreateCall(producer);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*producerCall, 2);
    llvm::Value *producerZmm1 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm1,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0),
        "ZMM1.call_out.producer", 2);
    llvm::CallInst *consumerCall = builder.CreateCall(consumer);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*consumerCall, 3);
    llvm::IRBuilder<> callInBuilder(consumerCall);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
        zmm1, i64, 64, 0, producerZmm1, "ZMM1.call_in.consumer", 3);
    builder.CreateRetVoid();
  }
  (void)i1;

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *consumerFacts = functionFacts(summary, "soft_launder_consumer");
  const auto *producerFacts = functionFacts(summary, "soft_launder_producer");
  const auto *outerFacts = functionFacts(summary, "soft_launder_outer");
  bool ok = expect(consumerFacts != nullptr && producerFacts != nullptr &&
                       outerFacts != nullptr,
                   "soft launder facts missing");
  const auto *consumerZmm1 =
      consumerFacts != nullptr ? registerFacts(*consumerFacts, "ZMM1")
                               : nullptr;
  const auto *producerZmm1 =
      producerFacts != nullptr ? registerFacts(*producerFacts, "ZMM1")
                               : nullptr;
  const auto *outerZmm1 =
      outerFacts != nullptr ? registerFacts(*outerFacts, "ZMM1") : nullptr;
  ok &= expect(consumerZmm1 != nullptr &&
                   !consumerZmm1->EntryDemanded.isZero(),
               "soft indirect call_in did not demand consumer ZMM1 entry");
  ok &= expect(producerZmm1 == nullptr || producerZmm1->LiveOut.isZero(),
               "soft indirect call_in was laundered to a hard producer ZMM1 "
               "return slot");
  ok &= expect(outerZmm1 != nullptr &&
                   !outerZmm1->BoundaryRead.isZero(),
               "soft indirect call_in ZMM1 did not stay a caller boundary "
               "read");
  const auto *producerShape = functionShape(summary, "soft_launder_producer");
  ok &= expect(producerShape != nullptr &&
                   producerShape->ReturnWidths.count("ZMM1") == 0,
               "soft launder producer grew a ZMM1 return field");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after soft launder demand test");
}

// 纯非浮点 clobber/入口来源的内部函数（调 free/strlen + 早退）即使 caller
// Hard 观察 ZMM0/ZMM1，也不得被注入浮点 LiveOut 或返回槽。
bool testFloatOutputPureExternalClobberAndEntryDoesNotCreateFloatReturn() {
  llvm::LLVMContext context;
  llvm::Module module("demand-float-pure-clobber", context);
  module.setDataLayout("e-p:64:64");
  attachZmm01FloatDemandAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *zmm1 =
      createRegisterGlobal(module, "ZMM1", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "RSP");
  auto *sink0 = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_clobber_sink0");
  auto *sink1 = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_clobber_sink1");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_clobber_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::APInt full = llvm::APInt::getAllOnes(512);
  llvm::APInt zero(512, 0);

  llvm::Function *strlenFn = llvm::Function::Create(
      llvm::FunctionType::get(i64, {llvm::PointerType::get(context, 0)},
                              false),
      llvm::GlobalValue::ExternalLinkage, "strlen", module);

  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "float_clobber_helper",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", helper);
    llvm::BasicBlock *callBlock =
        llvm::BasicBlock::Create(context, "call", helper);
    llvm::BasicBlock *early =
        llvm::BasicBlock::Create(context, "early", helper);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *entry0 = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
        zmm0, i64, 64, 0, nullptr, "ZMM0.entry.helper");
    llvm::Value *entry1 = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
        zmm1, i64, 64, 0, nullptr, "ZMM1.entry.helper");
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, callBlock, early);
    llvm::IRBuilder<> callBuilder(callBlock);
    llvm::CallInst *strlenCall = callBuilder.CreateCall(
        strlenFn, {llvm::ConstantPointerNull::get(
                       llvm::PointerType::get(context, 0))});
    notdec::bin2llvm::setNativeRegisterCallsiteId(*strlenCall, 1);
    llvm::Value *out0 = notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut,
        zmm0, i64, 64, 0, entry0, "ZMM0.call_out.strlen", 1);
    llvm::Value *out1 = notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut,
        zmm1, i64, 64, 0, entry1, "ZMM1.call_out.strlen", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
        i64, 64, 0, out0, "ZMM0.exit.helper");
    notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm1,
        i64, 64, 0, out1, "ZMM1.exit.helper");
    callBuilder.CreateRetVoid();
    llvm::IRBuilder<> earlyBuilder(early);
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
        i64, 64, 0, entry0, "ZMM0.exit.helper.early");
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm1,
        i64, 64, 0, entry1, "ZMM1.exit.helper.early");
    earlyBuilder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*helper, "ZMM0", zero, full, full);
  overrideRegisterSummaryMasks(*helper, "ZMM1", zero, full, full);

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "float_clobber_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *helperCall = builder.CreateCall(helper);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*helperCall, 2);
    llvm::Value *out0 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0),
        "ZMM0.call_out.helper", 2);
    llvm::Value *out1 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm1,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0),
        "ZMM1.call_out.helper", 2);
    builder.CreateStore(out0, sink0);
    builder.CreateStore(out1, sink1);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *helperFacts = functionFacts(summary, "float_clobber_helper");
  const auto *callerFacts = functionFacts(summary, "float_clobber_caller");
  bool ok = expect(helperFacts != nullptr && callerFacts != nullptr,
                   "float clobber facts missing");
  const auto *helperZmm0 =
      helperFacts != nullptr ? registerFacts(*helperFacts, "ZMM0") : nullptr;
  const auto *helperZmm1 =
      helperFacts != nullptr ? registerFacts(*helperFacts, "ZMM1") : nullptr;
  const auto *callerZmm0 =
      callerFacts != nullptr ? registerFacts(*callerFacts, "ZMM0") : nullptr;
  const auto *callerZmm1 =
      callerFacts != nullptr ? registerFacts(*callerFacts, "ZMM1") : nullptr;
  ok &= expect(helperZmm0 == nullptr || helperZmm0->LiveOut.isZero(),
               "pure external clobber helper got a ZMM0 LiveOut");
  ok &= expect(helperZmm1 == nullptr || helperZmm1->LiveOut.isZero(),
               "pure external clobber helper got a ZMM1 LiveOut");
  ok &= expect(callerZmm0 != nullptr && !callerZmm0->BoundaryRead.isZero(),
               "blocked ZMM0 did not become caller boundary read");
  ok &= expect(callerZmm1 != nullptr && !callerZmm1->BoundaryRead.isZero(),
               "blocked ZMM1 did not become caller boundary read");
  const auto *helperShape = functionShape(summary, "float_clobber_helper");
  ok &= expect(helperShape != nullptr &&
                   helperShape->ReturnWidths.count("ZMM0") == 0 &&
                   helperShape->ReturnWidths.count("ZMM1") == 0,
               "pure external clobber helper grew float return fields");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after float clobber demand test");
}

bool runFloatLocalDefinitionDemandCase(bool constantZero,
                                       const char *moduleName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachZmm01FloatDemandAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "ZMM1", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      constantZero ? "float_zero_sink" : "float_op_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::APInt full = llvm::APInt::getAllOnes(512);
  llvm::APInt low64 = llvm::APInt::getLowBitsSet(512, 64);
  llvm::APInt zero(512, 0);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      constantZero ? "float_zero_callee" : "float_op_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *bits = nullptr;
    if (constantZero) {
      bits = builder.CreateBitCast(
          llvm::ConstantFP::get(doubleType, 0.0), i64, "zero.bits");
    } else {
      llvm::Value *entryBits = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, zmm0,
          i64, 64, 0, nullptr, "ZMM0.entry.callee");
      llvm::Value *entryDouble = builder.CreateBitCast(
          entryBits, doubleType, "entry.double");
      llvm::Value *sum = builder.CreateFAdd(
          entryDouble, llvm::ConstantFP::get(doubleType, 1.0), "sum");
      bits = builder.CreateBitCast(sum, i64, "sum.bits");
    }
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, bits, "ZMM0.exit.callee");
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "ZMM0", constantZero ? zero : full,
                               zero, low64);

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      constantZero ? "float_zero_caller" : "float_op_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    llvm::Value *out = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "ZMM0.call_out.callee", 1);
    builder.CreateStore(out, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const char *calleeName =
      constantZero ? "float_zero_callee" : "float_op_callee";
  const auto *calleeFacts = functionFacts(summary, calleeName);
  bool ok = expect(calleeFacts != nullptr,
                   "local float definition facts missing");
  const auto *calleeZmm0 =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "ZMM0") : nullptr;
  ok &= expect(calleeZmm0 != nullptr &&
                   calleeZmm0->LiveOut ==
                       llvm::APInt::getLowBitsSet(512, 64),
               "local 0.0/float result did not keep ZMM0 LiveOut");
  const auto *calleeShape = functionShape(summary, calleeName);
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ReturnWidths.count("ZMM0") != 0 &&
                   calleeShape->ReturnWidths.at("ZMM0") == 64,
               "local 0.0/float result did not keep a double ZMM0 return "
               "slot");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after local float definition test");
}

// 负例/防误杀：callee 本地写 0.0 或浮点算术结果时，caller Hard 观察
// ZMM0 必须保留 ZMM0 LiveOut 与 double 返回槽。
bool testFloatOutputRealZeroConstantOrFloatDefKeepsFloatReturn() {
  bool ok =
      runFloatLocalDefinitionDemandCase(/*constantZero=*/true,
                                        "demand-float-zero-constant");
  ok &= runFloatLocalDefinitionDemandCase(/*constantZero=*/false,
                                          "demand-float-arithmetic");
  return ok;
}

// 次级整数 ABI 输出 RDX 的对称护栏夹具：
// - locallyDefinedRdx=false：callee 的 RDX 出口只来自入口透传与已知外部
//   strlen clobber（Phase 2 回退求解出 ExitOnlySecondaryIntClobberOrEntry）；
// - locallyDefinedRdx=true：callee 同时本地常量写 RAX 与 RDX（真实 128-bit
//   双返回，{RAX, RDX} 两个返回槽）。
// sound=false 时正例被拦截为 caller BoundaryRead；sound=true 或真实本地写时
// Hard 观察正常注入 callee LiveOut。
bool runSecondaryIntRdxGuardCase(llvm::StringRef moduleName, bool sound,
                                 bool locallyDefinedRdx,
                                 bool expectIntercepted,
                                 const char *liveOutMessage) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName.str(), context);
  module.setDataLayout("e-p:64:64");
  attachMultiOutputTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "secondary_rdx_sink");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "secondary_rdx_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *strlenDecl = llvm::Function::Create(
      llvm::FunctionType::get(i64, {ptrType}, false),
      llvm::GlobalValue::ExternalLinkage, "strlen", module);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "secondary_rdx_callee",
      module);
  if (locallyDefinedRdx) {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "RDX.exit.local");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 11), "RAX.exit.local");
    builder.CreateRetVoid();
  } else {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *callBlock =
        llvm::BasicBlock::Create(context, "call", callee);
    llvm::BasicBlock *early =
        llvm::BasicBlock::Create(context, "early", callee);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64, 64, 0, nullptr, "RDX.entry.callee");
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, callBlock, early);
    llvm::IRBuilder<> callBuilder(callBlock);
    llvm::CallInst *strlenCall = callBuilder.CreateCall(
        strlenDecl, {llvm::ConstantPointerNull::get(ptrType)});
    notdec::bin2llvm::setNativeRegisterCallsiteId(*strlenCall, 1);
    llvm::Value *postRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx,
        i64, 64, 0, entryRdx, "RDX.call_out.strlen", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64, 64, 0, postRdx, "RDX.exit.clobber");
    callBuilder.CreateRetVoid();
    llvm::IRBuilder<> earlyBuilder(early);
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64, 64, 0, entryRdx, "RDX.exit.early");
    earlyBuilder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(
      *callee, "RDX", llvm::APInt(64, 0),
      locallyDefinedRdx ? llvm::APInt(64, 0) : llvm::APInt::getAllOnes(64),
      llvm::APInt::getAllOnes(64));
  if (locallyDefinedRdx) {
    overrideRegisterSummaryMasks(*callee, "RAX", llvm::APInt(64, 0),
                                 llvm::APInt(64, 0),
                                 llvm::APInt::getAllOnes(64));
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "secondary_rdx_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    llvm::Value *observedRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx, i64,
        64, 0, llvm::ConstantInt::get(i64, 0), "RDX.call_out.callee", 1);
    builder.CreateStore(observedRdx, sink);
    if (locallyDefinedRdx) {
      llvm::Value *observedRax = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
          i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.callee", 1);
      builder.CreateStore(observedRax, sink);
    }
    builder.CreateRetVoid();
  }
  // caller 是根函数；把自身 primary ABI 输出标成未定义，避免根返回种子污染。
  overrideRegisterSummaryMasks(*caller, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.Sound = sound;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  const auto *calleeFacts = functionFacts(summary, "secondary_rdx_callee");
  const auto *callerFacts = functionFacts(summary, "secondary_rdx_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "secondary int RDX facts missing");
  const auto *calleeRdx =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "RDX") : nullptr;
  const auto *callerRdx =
      callerFacts != nullptr ? registerFacts(*callerFacts, "RDX") : nullptr;
  const auto *calleeShape = functionShape(summary, "secondary_rdx_callee");
  ok &= expect(calleeRdx != nullptr && callerRdx != nullptr,
               "secondary int RDX register facts missing");
  ok &= expect(calleeShape != nullptr,
               "secondary int RDX callee shape missing");
  if (expectIntercepted) {
    ok &= expect(calleeRdx != nullptr && calleeRdx->LiveOut.isZero(),
                 liveOutMessage);
    ok &= expect(callerRdx != nullptr && !callerRdx->BoundaryRead.isZero(),
                 "intercepted RDX observation did not become a caller "
                 "boundary read");
    ok &= expect(calleeShape != nullptr && calleeShape->Returns == 0 &&
                     calleeShape->ReturnWidths.count("RDX") == 0,
                 "intercepted secondary int RDX created a callee RDX return "
                 "slot");
  } else {
    ok &= expect(calleeRdx != nullptr && !calleeRdx->LiveOut.isZero(),
                 liveOutMessage);
    if (locallyDefinedRdx) {
      ok &= expect(calleeShape != nullptr && calleeShape->Returns == 2 &&
                       calleeShape->ReturnWidths.count("RAX") != 0 &&
                       calleeShape->ReturnWidths.count("RDX") != 0,
                   "real 128-bit RDX return lost its {RAX, RDX} dual return "
                   "slots");
    }
    if (locallyDefinedRdx || sound) {
      ok &= expect(callerRdx != nullptr && callerRdx->BoundaryRead.isZero(),
                   "RDX observation unexpectedly became a caller boundary "
                   "read");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after secondary int RDX "
                        "guard test");
}

// 正例：callee 出口只来自入口透传与已知非 128-bit 外部 strlen clobber，
// caller Hard 观察 RDX 必须被拦截为 caller BoundaryRead，不得注入 callee
// LiveOut。
bool testSecondaryIntRdxClobberEntryHardObservationIntercepted() {
  return runSecondaryIntRdxGuardCase(
      "demand-secondary-int-rdx-clobber-entry", /*sound=*/false,
      /*locallyDefinedRdx=*/false, /*expectIntercepted=*/true,
      "secondary int RDX clobber/entry exit was injected into callee "
      "LiveOut");
}

// 负例 1：Sound=true 时关闭次级整数护栏，同一 Hard 观察正常注入 LiveOut。
bool testSecondaryIntRdxClobberEntryNotInterceptedInSoundMode() {
  return runSecondaryIntRdxGuardCase(
      "demand-secondary-int-rdx-clobber-entry-sound", /*sound=*/true,
      /*locallyDefinedRdx=*/false, /*expectIntercepted=*/false,
      "sound mode lost the RDX LiveOut for the clobber/entry shape");
}

// 负例 2：callee 同时本地常量写 RAX 与 RDX（真实 128-bit 返回），Hard 观察
// 必须正常传播进 callee LiveOut，并保留 {RAX, RDX} 双返回槽。
bool testSecondaryIntRdxLocalDefinitionHardObservationPropagates() {
  return runSecondaryIntRdxGuardCase(
      "demand-secondary-int-rdx-local-definition", /*sound=*/false,
      /*locallyDefinedRdx=*/true, /*expectIntercepted=*/false,
      "locally defined RDX exit lost its callee LiveOut");
}

// 正例 2（Soft-only 混合路径护栏）：callee 的 RDX 既有本地定值出口（因此
// ExitOnlySecondaryIntClobberOrEntry == false）又有入口透传出口
// （MayBeEntry != 0）。caller 只通过间接调用 call_in 产生 Soft-only 观察时，
// 混合路径护栏必须把 mayEntry 位拦回 caller BoundaryRead。
bool testSecondaryIntRdxSoftOnlyMixedPathBlocked() {
  llvm::LLVMContext context;
  llvm::Module module("demand-secondary-int-rdx-soft-mixed", context);
  module.setDataLayout("e-p:64:64");
  attachMultiOutputTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "secondary_rdx_mixed_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "secondary_rdx_mixed_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *localBlock =
        llvm::BasicBlock::Create(context, "local", callee);
    llvm::BasicBlock *entryExit =
        llvm::BasicBlock::Create(context, "entry.exit", callee);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64, 64, 0, nullptr, "RDX.entry.mixed");
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, localBlock, entryExit);
    llvm::IRBuilder<> localBuilder(localBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        localBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64, 64, 0, llvm::ConstantInt::get(i64, 7), "RDX.exit.mixed.local");
    localBuilder.CreateRetVoid();
    llvm::IRBuilder<> passBuilder(entryExit);
    notdec::bin2llvm::createNativeRegisterBoundary(
        passBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64, 64, 0, entryRdx, "RDX.exit.mixed.entry");
    passBuilder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "RDX",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "secondary_rdx_mixed_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    llvm::Value *calleeRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx, i64,
        64, 0, llvm::ConstantInt::get(i64, 0), "RDX.call_out.mixed.callee", 1);
    llvm::CallInst *indirectCall = builder.CreateCall(
        voidType, llvm::ConstantPointerNull::get(builder.getPtrTy()));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 2);
    llvm::IRBuilder<> callInBuilder(indirectCall);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64, 64, 0, calleeRdx, "RDX.call_in.mixed.indirect", 2);
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*caller, "RAX", llvm::APInt(64, 0),
                               llvm::APInt(64, 0), llvm::APInt(64, 0));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *calleeFacts = functionFacts(summary, "secondary_rdx_mixed_callee");
  const auto *callerFacts = functionFacts(summary, "secondary_rdx_mixed_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "secondary int RDX mixed-path facts missing");
  const auto *calleeRdx =
      calleeFacts != nullptr ? registerFacts(*calleeFacts, "RDX") : nullptr;
  const auto *callerRdx =
      callerFacts != nullptr ? registerFacts(*callerFacts, "RDX") : nullptr;
  ok &= expect(calleeRdx != nullptr &&
                   !calleeRdx->MayBeEntry.isZero(),
               "secondary int RDX mixed callee lost MayBeEntry");
  ok &= expect(calleeRdx != nullptr && calleeRdx->LiveOut.isZero(),
               "soft-only mixed-path RDX observation injected callee LiveOut");
  ok &= expect(callerRdx != nullptr && !callerRdx->BoundaryRead.isZero(),
               "soft-only mixed-path RDX observation did not stay a caller "
               "boundary read");
  if (!ok) {
    return false;
  }
  return verifyOk(module,
                  "module failed verifier after secondary int RDX soft-only "
                  "mixed-path test");
}

// 正例 1（FUN_222900 经典形态）：R10.entry 只沿 entry -> join 的条件入臂
// 进入 mixed PHI，再由 join 的 store 观察。默认模式下 Phase 2 必须阻断它进入
// EntryDemanded：callee/caller 都不建 R10 形参、caller 不传播 R10 读；
// Phase 3 把 callee 的 entry 节点物化为唯一的 1 条局部 @R10 读。
bool testConditionalNonAbiEntryR10ContainedInClassicPhiShape() {
  llvm::LLVMContext context;
  llvm::Module module("demand-conditional-r10-classic-phi", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "conditional_r10_condition");
  auto *localSource = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "conditional_r10_local_source");
  auto *sink = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "conditional_r10_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = buildConditionalPhiEntryCallee(
      module, "conditional_r10_callee", r10, condition, localSource, sink);
  overrideRegisterSummaryMasks(*callee, "R10", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "conditional_r10_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *callerR10 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r10, i64,
        64, 0, nullptr, "caller.R10.entry");
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r10, i64,
        64, 0, callerR10, "caller.R10.call_in", 1);
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*caller, "R10", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *calleeFacts =
      functionFacts(summary, "conditional_r10_callee");
  const auto *callerFacts =
      functionFacts(summary, "conditional_r10_caller");
  bool ok = expect(calleeFacts != nullptr && callerFacts != nullptr,
                   "conditional R10 facts missing");
  if (calleeFacts != nullptr) {
    const auto *r10Facts = registerFacts(*calleeFacts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryDemanded, 64, 0),
                 "conditional R10 callee entry read reached EntryDemanded");
  }
  if (callerFacts != nullptr) {
    const auto *r10Facts = registerFacts(*callerFacts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryDemanded, 64, 0),
                 "contained callee R10 demanded propagated to caller");
  }
  const auto *calleeShape = functionShape(summary, "conditional_r10_callee");
  const auto *callerShape = functionShape(summary, "conditional_r10_caller");
  ok &= expect(calleeShape != nullptr &&
                   calleeShape->ParamWidths.count("R10") == 0,
               "conditional R10 callee formed an R10 parameter");
  ok &= expect(callerShape != nullptr &&
                   callerShape->ParamWidths.count("R10") == 0,
               "conditional R10 caller formed an R10 parameter");

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary rewriteSummary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  ok &= expect(rewriteSummary.RemainingBoundaryNodes == 0,
               "conditional R10 classic shape left boundary nodes");
  callee = module.getFunction("conditional_r10_callee");
  caller = module.getFunction("conditional_r10_caller");
  ok &= expect(callee != nullptr && caller != nullptr &&
                   callee->arg_size() == 0 && caller->arg_size() == 0,
               "Phase 3 formed an R10 parameter after containment");
  if (callee != nullptr && caller != nullptr) {
    ok &= expect(countRegisterReadsOfGlobal(*callee, r10) == 1,
                 "conditional R10 callee did not keep exactly one local read");
    ok &= expect(countRegisterReadsOfGlobal(*caller, r10) == 0,
                 "containment propagated an R10 read to the caller");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after conditional R10 phi test");
}

// 正例 2（select 单臂形态）：R10.entry 只经 select 的一条值臂被消费，
// 同样视为条件入口读，不进入 EntryDemanded、不建 R10 形参。
bool testConditionalNonAbiEntryR10ContainedInSelectShape() {
  llvm::LLVMContext context;
  llvm::Module module("demand-conditional-r10-select", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "conditional_select_r10_condition");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "conditional_select_r10_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "conditional_select_r10_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *r10Entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r10, i64,
        64, 0, nullptr, "R10.entry");
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    llvm::Value *selected =
        builder.CreateSelect(take, r10Entry, llvm::ConstantInt::get(i64, 0),
                             "R10.select");
    builder.CreateStore(selected, sink);
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "R10", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "conditional_select_r10_callee");
  bool ok = expect(facts != nullptr, "conditional select R10 facts missing");
  if (facts != nullptr) {
    const auto *r10Facts = registerFacts(*facts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryDemanded, 64, 0),
                 "select single-arm R10 reached EntryDemanded");
  }
  const auto *shape = functionShape(summary, "conditional_select_r10_callee");
  ok &= expect(shape != nullptr && shape->ParamWidths.count("R10") == 0,
               "select single-arm R10 formed a parameter");
  return ok &&
         verifyOk(module,
                  "module failed verifier after conditional R10 select test");
}

// 负例 1：入口块直接 store R10.entry 是无条件必观察，必须照常建 R10 形参。
bool testUnconditionalNonAbiEntryR10KeepsParam() {
  llvm::LLVMContext context;
  llvm::Module module("demand-unconditional-r10", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RSP");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "unconditional_r10_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "unconditional_r10_callee",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *r10Entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r10, i64,
        64, 0, nullptr, "R10.entry");
    builder.CreateStore(r10Entry, sink);
    builder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "R10", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto *facts = functionFacts(summary, "unconditional_r10_callee");
  bool ok = expect(facts != nullptr, "unconditional R10 facts missing");
  if (facts != nullptr) {
    const auto *r10Facts = registerFacts(*facts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryDemanded, 64, ~0ULL),
                 "unconditional R10 entry read was wrongly contained");
  }
  const auto *shape = functionShape(summary, "unconditional_r10_callee");
  ok &= expect(shape != nullptr && shape->ParamWidths.count("R10") != 0 &&
                   shape->ParamWidths.at("R10") == 64,
               "unconditional R10 did not keep its i64 parameter");
  return ok &&
         verifyOk(module, "module failed verifier after unconditional R10 test");
}

// 负例 2：then/else 两条分支都直接观察 R10.entry，所有返回路径都必观察，
// 必须照常建 R10 形参。
bool testAllBranchNonAbiEntryR10KeepsParam() {
  llvm::LLVMContext context;
  llvm::Module module("demand-allbranch-r10", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "allbranch_r10_condition");
  auto *sinkThen = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "allbranch_r10_sink_then");
  auto *sinkElse = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "allbranch_r10_sink_else");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "allbranch_r10_callee",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", callee);
    llvm::BasicBlock *thenBlock =
        llvm::BasicBlock::Create(context, "then", callee);
    llvm::BasicBlock *elseBlock =
        llvm::BasicBlock::Create(context, "else", callee);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", callee);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *r10Entry = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r10,
        i64, 64, 0, nullptr, "R10.entry");
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, thenBlock, elseBlock);
    llvm::IRBuilder<> thenBuilder(thenBlock);
    thenBuilder.CreateStore(r10Entry, sinkThen);
    thenBuilder.CreateBr(merge);
    llvm::IRBuilder<> elseBuilder(elseBlock);
    elseBuilder.CreateStore(r10Entry, sinkElse);
    elseBuilder.CreateBr(merge);
    llvm::IRBuilder<> mergeBuilder(merge);
    mergeBuilder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*callee, "R10", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto *facts = functionFacts(summary, "allbranch_r10_callee");
  bool ok = expect(facts != nullptr, "all-branch R10 facts missing");
  if (facts != nullptr) {
    const auto *r10Facts = registerFacts(*facts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->EntryDemanded, 64, ~0ULL),
                 "all-branch R10 entry read was wrongly contained");
  }
  const auto *shape = functionShape(summary, "allbranch_r10_callee");
  ok &= expect(shape != nullptr && shape->ParamWidths.count("R10") != 0 &&
                   shape->ParamWidths.at("R10") == 64,
               "all-branch R10 did not keep its i64 parameter");
  return ok &&
         verifyOk(module, "module failed verifier after all-branch R10 test");
}

// 负例 3：ABI 输入寄存器 RDI 走相同条件 PHI 不得阻断；Sound 模式下的 R10
// 条件 PHI 也不得阻断，两者都必须正常建入口形参。
bool testConditionalEntryContainmentSkipsAbiInputAndSoundMode() {
  auto runCase = [](llvm::StringRef registerName, bool sound,
                    uint64_t expectedMask, uint64_t expectedParamBits,
                    llvm::StringRef moduleName, llvm::StringRef functionName) {
    llvm::LLVMContext context;
    llvm::Module module(moduleName, context);
    module.setDataLayout("e-p:64:64");
    attachTestAbiWithInputs(module, {"RDI"});
    llvm::Type *i1 = llvm::Type::getInt1Ty(context);
    llvm::Type *i32 = llvm::Type::getInt32Ty(context);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::GlobalVariable *reg = createRegisterGlobal(module, registerName.str());
    (void)createRegisterGlobal(module, "RSP");
    auto *condition = new llvm::GlobalVariable(
        module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (functionName + "_condition").str());
    auto *localSource = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (functionName + "_local_source").str());
    auto *sink = new llvm::GlobalVariable(
        module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        (functionName + "_sink").str());
    llvm::Function *callee = buildConditionalPhiEntryCallee(
        module, functionName.str(), reg, condition, localSource, sink);
    overrideRegisterSummaryMasks(*callee, registerName,
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt::getAllOnes(64),
                                 llvm::APInt::getAllOnes(64));
    notdec::bin2llvm::NativeRegisterDemandOptions options;
    options.Sound = sound;
    notdec::bin2llvm::NativeRegisterDemandSummary summary =
        notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
    if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
      module.print(llvm::errs(), nullptr);
    }
    const auto *facts = functionFacts(summary, functionName);
    bool ok = expect(facts != nullptr,
                     "ABI input / Sound conditional entry facts missing");
    if (facts != nullptr) {
      const auto *regFacts = registerFacts(*facts, registerName);
      ok &= expect(regFacts != nullptr &&
                       maskEquals(regFacts->EntryDemanded, 64, expectedMask),
                   "ABI input / Sound conditional entry was wrongly contained");
    }
    const auto *shape = functionShape(summary, functionName);
    ok &= expect(shape != nullptr &&
                     shape->ParamWidths.count(registerName.str()) != 0 &&
                     static_cast<uint64_t>(
                         shape->ParamWidths.at(registerName.str())) ==
                         expectedParamBits,
                 "ABI input / Sound conditional entry did not keep its "
                 "parameter");
    return ok && verifyOk(module,
                          "module failed verifier after ABI/Sound guard test");
  };
  bool ok =
      runCase("RDI", /*sound=*/false, /*expectedMask=*/0xFFFFFFFFULL,
              /*expectedParamBits=*/32, "demand-conditional-rdi-abi",
              "conditional_rdi_abi_callee");
  ok &= runCase("R10", /*sound=*/true, /*expectedMask=*/~0ULL,
                /*expectedParamBits=*/64, "demand-conditional-r10-sound",
                "conditional_r10_sound_callee");
  return ok;
}

// 长 PHI 环收敛：512 个 PHI 首尾相接成环，单个 sink 要求整 i64 被观察位。
// 被观察位必须沿整条 PHI 环单调传播到入口读，并快速收敛为合法结果。
bool testLongPhiRingConvergesToEntryDemand() {
  constexpr unsigned kRingSize = 512;
  llvm::LLVMContext context;
  llvm::Module module("demand-long-phi-ring", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "long_phi_ring_condition");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "long_phi_ring_sink");
  llvm::Function *root = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "long_phi_ring_root", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *loop = llvm::BasicBlock::Create(context, "loop", root);
  llvm::BasicBlock *done = llvm::BasicBlock::Create(context, "done", root);
  {
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64, 64, 0, nullptr, "ring.RDI.entry");
    entryBuilder.CreateBr(loop);
    llvm::IRBuilder<> loopBuilder(loop);
    std::vector<llvm::PHINode *> phis;
    phis.reserve(kRingSize);
    for (unsigned index = 0; index < kRingSize; ++index) {
      phis.push_back(loopBuilder.CreatePHI(
          i64, 2, "ring.phi." + std::to_string(index)));
    }
    for (unsigned index = 0; index < kRingSize; ++index) {
      llvm::Value *entryValue =
          index == 0 ? entryRdi
                     : llvm::ConstantInt::get(i64, index + 1);
      phis[index]->addIncoming(entryValue, entry);
      phis[index]->addIncoming(phis[(index + 1) % kRingSize], loop);
    }
    loopBuilder.CreateStore(phis.front(), sink);
    llvm::Value *take = loopBuilder.CreateLoad(i1, condition, "take");
    loopBuilder.CreateCondBr(take, loop, done);
    llvm::IRBuilder<> doneBuilder(done);
    doneBuilder.CreateRetVoid();
  }
  overrideRegisterSummaryMasks(*root, "RDI", llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64));
  const auto start = std::chrono::steady_clock::now();
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  const auto elapsedMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();
  const auto *facts = functionFacts(summary, "long_phi_ring_root");
  bool ok = expect(facts != nullptr, "long phi ring facts missing");
  ok &= expect(summary.IrUnchanged,
               "long phi ring analysis modified the module");
  if (facts != nullptr) {
    const auto *rdiFacts = registerFacts(*facts, "RDI");
    ok &= expect(rdiFacts != nullptr, "long phi ring RDI facts missing");
    ok &= expect(rdiFacts != nullptr &&
                     maskEquals(rdiFacts->EntryDemanded, 64, ~0ULL),
                 "long phi ring demand did not reach RDI entry read");
  }
  const auto *shape = functionShape(summary, "long_phi_ring_root");
  ok &= expect(shape != nullptr && shape->ParamWidths.count("RDI") != 0 &&
                   shape->ParamWidths.at("RDI") == 64,
               "long phi ring did not build its i64 RDI parameter");
  ok &= expect(elapsedMs < 1000,
               "long phi ring took too long to converge");
  return ok && verifyOk(module,
                        "module failed verifier after long phi ring test");
}

// Trunc 低位切片 PHI 守卫公共构造：header 块内 %guard 与 %r9 为配对 PHI，
// false 边 store %r9；分支条件为 icmp eq (add (trunc i64 %guard to i32), 1), 0，
// 复现 087ce18 后 php-ffi FUN_1c570 处标量整宽 PHI 形态。
// 正例 guardBadValue=0xffffffff（低 32 位 +1 归零，与 false 边矛盾），
// 负例 guardBadValue=0x100000001（低 32 位为 1，不矛盾）。
bool runPhiGuardTruncCase(const char *moduleName, const char *functionName,
                          uint64_t guardBadValue, uint64_t expectedMask,
                          const char *failureLabel) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  attachTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr, "sink");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i1}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::ExternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *bbBad =
      llvm::BasicBlock::Create(context, "bb_bad", function);
  llvm::BasicBlock *bbOk =
      llvm::BasicBlock::Create(context, "bb_ok", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *storeBlock =
      llvm::BasicBlock::Create(context, "store_bb", function);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip_bb", function);

  llvm::IRBuilder<> entryBuilder(entry);
  llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
      entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9,
      i64, 64, 0, nullptr, "R9.entry");
  entryBuilder.CreateCondBr(function->getArg(0), bbBad, bbOk);

  llvm::IRBuilder<> badBuilder(bbBad);
  badBuilder.CreateBr(header);
  llvm::IRBuilder<> okBuilder(bbOk);
  okBuilder.CreateBr(header);

  llvm::IRBuilder<> headerBuilder(header);
  llvm::PHINode *guardPhi = headerBuilder.CreatePHI(i64, 2, "guard");
  llvm::PHINode *r9Phi = headerBuilder.CreatePHI(i64, 2, "r9");
  guardPhi->addIncoming(llvm::ConstantInt::get(i64, guardBadValue), bbBad);
  guardPhi->addIncoming(llvm::ConstantInt::get(i64, 77), bbOk);
  r9Phi->addIncoming(entryR9, bbBad);
  r9Phi->addIncoming(llvm::ConstantInt::get(i64, 12), bbOk);
  llvm::Value *low = headerBuilder.CreateTrunc(guardPhi, i32, "guard_low");
  llvm::Value *plusOne = headerBuilder.CreateAdd(
      low, llvm::ConstantInt::get(i32, 1), "guard_plus_one");
  llvm::Value *guard = headerBuilder.CreateICmpEQ(
      plusOne, llvm::ConstantInt::get(i32, 0), "guard_is_zero");
  headerBuilder.CreateCondBr(guard, skipBlock, storeBlock);

  llvm::IRBuilder<> storeBuilder(storeBlock);
  storeBuilder.CreateStore(r9Phi, sink);
  storeBuilder.CreateRetVoid();

  llvm::IRBuilder<> skipBuilder(skipBlock);
  skipBuilder.CreateRetVoid();

  overrideRegisterSummaryMasks(*function, "R9",
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt::getAllOnes(64),
                               llvm::APInt(64, 0));
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, functionName);
  bool ok = expect(facts != nullptr, "trunc phi-guard facts missing");
  const notdec::bin2llvm::NativeRegisterDemandRegisterFacts *r9Facts =
      facts != nullptr ? registerFacts(*facts, "R9") : nullptr;
  ok &= expect(r9Facts != nullptr, "trunc phi-guard R9 facts missing");
  ok &= expect(r9Facts != nullptr &&
                   maskEquals(r9Facts->EntryDemanded, 64, expectedMask),
               failureLabel);
  ok &= expect(r9Facts != nullptr &&
                   maskEquals(r9Facts->EntryObserved, 64, expectedMask),
               failureLabel);
  return ok && verifyOk(module,
                        "module failed verifier after trunc phi-guard test");
}

// 正例：trunc i64 %guard to i32 低 32 位 +1 归零，与 false 边矛盾，剪掉
// bb_bad 入边（携带 R9.entry），R9 入口不被需求。
bool testPhiGuardTruncLowSlicePrunesEntryR9() {
  return runPhiGuardTruncCase(
      "demand-phi-guard-trunc-pos", "phi_guard_trunc_pos", 0xffffffffULL, 0,
      "trunc low-slice phi guard did not prune R9.entry");
}

// 负例：bb_bad 入边 0x100000001 低 32 位为 1，+1 后为 2 != 0，与 false 边
// 不矛盾，保守保留 R9.entry 全宽需求。
bool testPhiGuardTruncLowSliceNonContradictionKeepsEntryR9() {
  return runPhiGuardTruncCase(
      "demand-phi-guard-trunc-neg", "phi_guard_trunc_neg", 0x100000001ULL,
      ~0ULL, "trunc low-slice non-contradicting guard pruned R9.entry");
}

// 同时具有整数主返回槽 RAX 与浮点返回槽 XMM0 的测试 ABI：用于验证
// 只在浮点/向量寄存器返回的外部原型（cos/pow 等）的 call_out(@RAX) 只是
// 非返回 clobber，不会注入根函数的 ABI 返回槽 LiveOut。
void attachFloatExternalReturnTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__float_external_return_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "RDI";
  abi.Inputs.push_back(input);

  notdec::bin2llvm::NativeAbiParamEntry intOutput;
  intOutput.MinSize = 1;
  intOutput.MaxSize = 8;
  intOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  intOutput.Storage.Name = "RAX";
  abi.Outputs.push_back(intOutput);

  notdec::bin2llvm::NativeAbiParamEntry floatOutput;
  floatOutput.MinSize = 4;
  floatOutput.MaxSize = 8;
  floatOutput.MetaType = "float";
  floatOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  floatOutput.Storage.Name = "XMM0_Qa";
  abi.Outputs.push_back(floatOutput);

  for (const char *name : {"RAX", "XMM0"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 正例 1：根函数调用默认原型里的 double cos(double)（TypedReturn=Double，
// MaxReturnRegisters=1，只在浮点寄存器返回），退出路径的 @RAX 只来自该调用
// 的 call_out clobber，没有本地写 @RAX：不能把 RAX 当作返回槽，LiveOut 为 0。
bool testRootExternalFloatReturnCosSuppressesAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-external-cos", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee cosFn = module.getOrInsertFunction(
      "cos", llvm::FunctionType::get(doubleType, {doubleType}, false));
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "external_cos_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *cosCall = builder.CreateCall(
        cosFn, {llvm::ConstantFP::get(doubleType, 1.0)});
    notdec::bin2llvm::setNativeRegisterCallsiteId(*cosCall, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.cos", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "external_cos_root");
  bool ok = expect(facts != nullptr, "external cos root facts missing");
  const auto *raxFacts =
      facts != nullptr ? registerFacts(*facts, "RAX") : nullptr;
  ok &= expect(raxFacts != nullptr, "external cos root RAX facts missing");
  ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, 0),
               "cos call_out(@RAX) clobber was treated as ABI return LiveOut");
  return ok && verifyOk(module,
                        "module failed verifier after external cos root test");
}

// 正例 2：根函数两条出口路径。早退路径把 @RAX 写成 0（真实返回值路径会
// 否决 exitRegisterHasOnlyVoidOrEntrySources），另一条路径调用默认原型里的
// double pow(double, double) 后不本地写 @RAX。只要存在这条 float-only 外部
// 调用的 call_out(@RAX) 出口，AnyKnownVoidClobberPath 就应抑制 LiveOut(RAX)。
bool testRootExternalFloatReturnPowEarlyReturnPathSuppressesAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-external-pow", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  llvm::Type *i1 = llvm::Type::getInt1Ty(context);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "pow_path_condition");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee powFn = module.getOrInsertFunction(
      "pow",
      llvm::FunctionType::get(doubleType, {doubleType, doubleType}, false));
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "external_pow_root",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *early =
      llvm::BasicBlock::Create(context, "early", root);
  llvm::BasicBlock *powPath =
      llvm::BasicBlock::Create(context, "pow_path", root);
  {
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *take = entryBuilder.CreateLoad(i1, condition, "take");
    entryBuilder.CreateCondBr(take, early, powPath);

    llvm::IRBuilder<> earlyBuilder(early);
    storeRegister(earlyBuilder, rax, llvm::ConstantInt::get(i64, 0), "RAX");
    llvm::Value *earlyReturned =
        loadRegister(earlyBuilder, rax, "RAX", "RAX.early");
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64, 64, 0, earlyReturned, "RAX.exit.early");
    earlyBuilder.CreateRetVoid();

    llvm::IRBuilder<> powBuilder(powPath);
    llvm::CallInst *powCall = powBuilder.CreateCall(
        powFn, {llvm::ConstantFP::get(doubleType, 2.0),
                llvm::ConstantFP::get(doubleType, 3.0)});
    notdec::bin2llvm::setNativeRegisterCallsiteId(*powCall, 2);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        powBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.pow", 2);
    notdec::bin2llvm::createNativeRegisterBoundary(
        powBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64, 64, 0, post, "RAX.exit.pow");
    powBuilder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "external_pow_root");
  bool ok = expect(facts != nullptr, "external pow root facts missing");
  const auto *raxFacts =
      facts != nullptr ? registerFacts(*facts, "RAX") : nullptr;
  ok &= expect(raxFacts != nullptr, "external pow root RAX facts missing");
  ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, 0),
               "pow call_out(@RAX) exit path did not suppress ABI return "
               "LiveOut");
  return ok && verifyOk(module,
                        "module failed verifier after external pow root test");
}

// 正例 3：外部声明用显式 ReturnSlots=[{"ZMM0",64}] 只返回 ZMM0，不覆盖
// RAX：call_out(@RAX) 是已知非返回 clobber，LiveOut(RAX) 必须被抑制。
// 负例（寄存器别名）：ReturnSlots 用 "EAX" 覆盖映射后的 RAX 时不得抑制。
bool testRootExternalExplicitReturnSlotsSuppressesAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-explicit-return-slots", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *zmmType = llvm::IntegerType::get(context, 512);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *zmmExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "explicit_zmm_external",
      module);
  llvm::Function *eaxExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "explicit_eax_external",
      module);

  auto makeRoot = [&](const char *name, llvm::Function *callee,
                      uint64_t callsiteId) {
    llvm::Function *root = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *calleeCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*calleeCall, callsiteId);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out", callsiteId);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
    return root;
  };
  makeRoot("explicit_zmm_root", zmmExternal, 1);
  makeRoot("explicit_eax_root", eaxExternal, 2);

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  notdec::bin2llvm::NativeExternalPrototype zmmPrototype;
  zmmPrototype.ReturnSlots.push_back({"ZMM0", 64});
  options.ExternalPrototypes["explicit_zmm_external"] = zmmPrototype;
  notdec::bin2llvm::NativeExternalPrototype eaxPrototype;
  eaxPrototype.ReturnSlots.push_back({"EAX", 64});
  options.ExternalPrototypes["explicit_eax_external"] = eaxPrototype;

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  auto liveOut = [&](llvm::StringRef name, uint64_t expected,
                     const char *message) {
    const auto *facts = functionFacts(summary, name);
    if (!expect(facts != nullptr, "explicit return slot root facts missing")) {
      return false;
    }
    const auto *raxFacts = registerFacts(*facts, "RAX");
    if (!expect(raxFacts != nullptr,
                "explicit return slot root RAX facts missing")) {
      return false;
    }
    return expect(maskEquals(raxFacts->LiveOut, 64, expected), message);
  };

  bool ok = true;
  ok &= liveOut("explicit_zmm_root", 0,
                "explicit ZMM0 ReturnSlots did not suppress RAX LiveOut");
  ok &= liveOut("explicit_eax_root", ~0ULL,
                "EAX ReturnSlots alias failed to keep RAX LiveOut");
  return ok && verifyOk(
                   module,
                   "module failed verifier after explicit return slots test");
}

// 负例 1：strlen 默认原型是 PointerSized 整数返回（占 RAX），不能误判为
// 非返回 clobber，LiveOut(RAX) 必须保持活跃。
bool testRootExternalIntegerReturnStrlenKeepsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-external-strlen", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee strlenFn = module.getOrInsertFunction(
      "strlen", llvm::FunctionType::get(i64, {ptrType}, false));
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "external_strlen_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *strlenCall = builder.CreateCall(
        strlenFn, {llvm::ConstantPointerNull::get(ptrType)});
    notdec::bin2llvm::setNativeRegisterCallsiteId(*strlenCall, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.strlen", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "external_strlen_root");
  bool ok = expect(facts != nullptr, "external strlen root facts missing");
  const auto *raxFacts =
      facts != nullptr ? registerFacts(*facts, "RAX") : nullptr;
  ok &= expect(raxFacts != nullptr, "external strlen root RAX facts missing");
  ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, ~0ULL),
               "strlen integer return lost its ABI return LiveOut");
  return ok && verifyOk(
                   module,
                   "module failed verifier after external strlen root test");
}

// 负例 2：原型表里没有的未知外部函数可能返回任意值，LiveOut(RAX) 必须保持活跃。
bool testRootExternalUnknownCalleeKeepsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-external-unknown", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee unknownExternal = module.getOrInsertFunction(
      "float_abi_unknown_external", voidType);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "external_unknown_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *unknownCall = builder.CreateCall(unknownExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*unknownCall, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out.unknown", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "external_unknown_root");
  bool ok = expect(facts != nullptr, "external unknown root facts missing");
  const auto *raxFacts =
      facts != nullptr ? registerFacts(*facts, "RAX") : nullptr;
  ok &= expect(raxFacts != nullptr, "external unknown root RAX facts missing");
  ok &= expect(raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, ~0ULL),
               "unknown external call lost its ABI return LiveOut");
  return ok && verifyOk(
                   module,
                   "module failed verifier after external unknown root test");
}

// 负例 3：外部原型 ReturnSlots 里有解析不到的寄存器名时，不能静默跳过该
// 槽位并断定 RAX 不是返回寄存器；必须保守保持 ABI 返回槽 LiveOut(RAX) 活跃。
bool testRootExternalUnresolvedReturnSlotKeepsAbiReturnLive() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-unresolved-return-slot", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee unresolvedExternal = module.getOrInsertFunction(
      "unresolved_slot_external", voidType);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "unresolved_slot_root",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *call = builder.CreateCall(unresolvedExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.ReturnSlots.push_back({"UNKNOWN_REG", 64});
  options.ExternalPrototypes["unresolved_slot_external"] = prototype;

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "unresolved_slot_root");
  bool ok = expect(facts != nullptr, "unresolved slot root facts missing");
  const auto *raxFacts =
      facts != nullptr ? registerFacts(*facts, "RAX") : nullptr;
  ok &= expect(raxFacts != nullptr, "unresolved slot root RAX facts missing");
  ok &= expect(raxFacts != nullptr &&
                   maskEquals(raxFacts->LiveOut, 64, ~0ULL),
               "unresolved ReturnSlots name silently dropped ABI return LiveOut");
  return ok && verifyOk(
                   module,
                   "module failed verifier after unresolved return slot test");
}

// 负例 4：ReturnSlots=[{"RAX",64}] 且 MaxReturnRegisters=0 时，ReturnSlots
// 优先于 MaxReturnRegisters，RAX 明确是返回寄存器，LiveOut(RAX) 必须保持活跃。
bool testRootExternalExplicitReturnSlotTakesPrecedenceOverVoidMaxReturns() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-return-slot-precedence", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::FunctionCallee callee = module.getOrInsertFunction(
      "explicit_rax_void_external", voidType);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "explicit_rax_void_root", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", root));
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *post = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "RAX.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, post, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeRegisterDemandOptions options;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.MaxReturnRegisters = 0;
  prototype.ReturnSlots.push_back({"RAX", 64});
  options.ExternalPrototypes["explicit_rax_void_external"] = prototype;

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  const auto *facts = functionFacts(summary, "explicit_rax_void_root");
  bool ok = expect(facts != nullptr, "return slot precedence facts missing");
  const auto *raxFacts =
      facts != nullptr ? registerFacts(*facts, "RAX") : nullptr;
  ok &= expect(raxFacts != nullptr,
               "return slot precedence RAX facts missing");
  ok &= expect(
      raxFacts != nullptr && maskEquals(raxFacts->LiveOut, 64, ~0ULL),
      "MaxReturnRegisters=0 took precedence over explicit ReturnSlots");
  return ok && verifyOk(
                   module,
                   "module failed verifier after return slot precedence test");
}

// ---------------------------------------------------------------------------
// 决策项 1：无内部调用者根函数主浮点 ABI 返回初始化（互斥回退 + 严格标量浮点
// 判据 + 32/64 位落点 + 只覆盖 ZMM0/v0 不碰 ST0）+ AArch64 128 位浮点槽收口。
// ---------------------------------------------------------------------------

llvm::Function *createVoidExternalDeclaration(
    llvm::Module &module, llvm::StringRef name,
    llvm::ArrayRef<llvm::Type *> params = {}) {
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()),
                              params, false);
  return llvm::Function::Create(voidType, llvm::GlobalValue::ExternalLinkage,
                                name, module);
}

llvm::Value *createSuppressedIntegerEntry(llvm::IRBuilder<> &builder,
                                          llvm::GlobalVariable *reg) {
  llvm::Type *i64 = llvm::Type::getInt64Ty(reg->getContext());
  return notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, reg, i64,
      64, 0, nullptr, reg->getName().str() + ".entry");
}

void createSuppressedIntegerExit(llvm::IRBuilder<> &builder,
                                 llvm::GlobalVariable *reg,
                                 llvm::Value *entryValue) {
  llvm::Type *i64 = llvm::Type::getInt64Ty(reg->getContext());
  notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, reg, i64,
      64, 0, entryValue, reg->getName().str() + ".exit");
}

llvm::Value *createDynamicScalarOperand(llvm::IRBuilder<> &builder,
                                        llvm::Module &module, llvm::Type *type,
                                        llvm::StringRef name) {
  auto *global = new llvm::GlobalVariable(
      module, type, false, llvm::GlobalValue::ExternalLinkage, nullptr, name);
  return builder.CreateLoad(type, global, name + ".value");
}

void attachRootFloatFacts(llvm::Function &function, llvm::StringRef unitName,
                          unsigned registerWidth, unsigned definedBits) {
  overrideRegisterSummaryMasks(
      function, unitName, llvm::APInt(registerWidth, 0),
      llvm::APInt(registerWidth, 0),
      llvm::APInt::getLowBitsSet(registerWidth, definedBits));
}

bool expectLiveOutMask(
    const notdec::bin2llvm::NativeRegisterDemandSummary &summary,
    llvm::StringRef functionName, llvm::StringRef registerName,
    unsigned width, const llvm::APInt &expected, const char *message) {
  const auto *facts = functionFacts(summary, functionName);
  if (!expect(facts != nullptr, "root float ABI function facts missing")) {
    return false;
  }
  const auto *regFacts =
      facts != nullptr ? registerFacts(*facts, registerName) : nullptr;
  if (!expect(regFacts != nullptr, "root float ABI register facts missing")) {
    return false;
  }
  return expect(regFacts != nullptr &&
                    regFacts->LiveOut.getBitWidth() == width &&
                    regFacts->LiveOut == expected,
                message);
}

bool rewriteAndCheckReturnType(llvm::Module &module, llvm::StringRef name,
                               llvm::Type *expectedType,
                               const char *message) {
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *function = module.getFunction(name);
  return expect(function != nullptr && function->getReturnType() == expectedType,
                message);
}

// 正例 1：x86_64 double 根函数，pow call_out / fmul / NaN/0.0 常量三分支
// PHI 出口 → 注入 ZMM0 low64 LiveOut，接口重建返回 double。
bool testRootX86FloatAbiReturnDoublePowerFmulAndConstants() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-x86-double", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *selector = new llvm::GlobalVariable(
      module, i32, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_double_selector");
  llvm::Function *powFn = createVoidExternalDeclaration(module, "pow");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_double_pow_fmul", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *powBlock =
      llvm::BasicBlock::Create(context, "pow", root);
  llvm::BasicBlock *fmulBlock =
      llvm::BasicBlock::Create(context, "fmul", root);
  llvm::BasicBlock *constBlock =
      llvm::BasicBlock::Create(context, "const", root);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", root);
  llvm::Value *raxEntry = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *which = builder.CreateLoad(i32, selector, "which");
    llvm::SwitchInst *sw = builder.CreateSwitch(which, fmulBlock, 2);
    sw->addCase(llvm::ConstantInt::get(i32, 0), powBlock);
    sw->addCase(llvm::ConstantInt::get(i32, 1), constBlock);
  }
  llvm::Value *powOut = nullptr;
  {
    llvm::IRBuilder<> builder(powBlock);
    llvm::CallInst *powCall = builder.CreateCall(powFn);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*powCall, 1);
    powOut = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "ZMM0.call_out.pow", 1);
    builder.CreateBr(join);
  }
  llvm::Value *fmulBits = nullptr;
  {
    llvm::IRBuilder<> builder(fmulBlock);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, doubleType, "root_double_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(doubleType, 4.0), "root.double.fmul");
    fmulBits = builder.CreateBitCast(value, i64, "root.double.bits");
    builder.CreateBr(join);
  }
  llvm::Value *nanBits =
      llvm::ConstantInt::get(i64, 0x7ff8000000000000ULL);
  {
    llvm::IRBuilder<> builder(constBlock);
    builder.CreateBr(join);
  }
  {
    llvm::IRBuilder<> builder(join);
    auto *phi = builder.CreatePHI(i64, 3, "root.double.phi");
    phi->addIncoming(powOut, powBlock);
    phi->addIncoming(fmulBits, fmulBlock);
    phi->addIncoming(nanBits, constBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, phi, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_double_pow_fmul", "ZMM0", 512,
      llvm::APInt::getLowBitsSet(512, 64),
      "x86 double float root did not get ZMM0 low64 LiveOut");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_double_pow_fmul", doubleType,
      "x86 double float root did not rewrite to double");
  return ok && verifyOk(
                   module,
                   "module failed verifier after x86 double float root test");
}

bool runX86RootFloat32AbiCase(bool zextTo64, const char *moduleName,
                              const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit", root);
  llvm::Value *raxEntry = nullptr;
  llvm::Value *bits32 = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, floatType, "root_f32_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(floatType, 2.0), "root.f32.fmul");
    bits32 = builder.CreateBitCast(value, i32, "root.f32.bits");
    builder.CreateBr(exitBlock);
  }
  {
    llvm::IRBuilder<> builder(exitBlock);
    if (!zextTo64) {
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
          i32, 32, 0, bits32, "ZMM0.exit");
    } else {
      llvm::Value *wide = builder.CreateZExt(bits32, i64, "root.f32.zext");
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
          i64, 64, 0, wide, "ZMM0.exit");
    }
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  if (zextTo64) {
    // 按全 64 位定义构造：低 64 位 must-def 且 mayEntry 高 32 位保留非 0
    // 但非全 1 的入口可能值（bit 32）。这样不能再靠入口零位或全 64 位兜底，
    // 只有 valueHighBitsProvablyZero 正确证明 ZExt 高位为零才能落 32 位。
    llvm::APInt mayEntry = llvm::APInt::getLowBitsSet(512, 33) ^
                           llvm::APInt::getLowBitsSet(512, 32);
    overrideRegisterSummaryMasks(*root, "ZMM0", llvm::APInt(512, 0), mayEntry,
                                 llvm::APInt::getLowBitsSet(512, 64));
  } else {
    attachRootFloatFacts(*root, "ZMM0", 512, 32);
  }

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, functionName, "ZMM0", 512, llvm::APInt::getLowBitsSet(512, 32),
      "x86 float root did not get ZMM0 low32 LiveOut");
  ok &= rewriteAndCheckReturnType(
      module, functionName, floatType,
      "x86 float root did not rewrite to float");
  return ok &&
         verifyOk(module,
                  "module failed verifier after x86 float root test");
}

// 正例 2：x86_64 float 32 位根函数，分别覆盖 32 位 exit 与 reservoir
// 高 32 位清零的 64 位 exit（zext i32 -> i64）两种落点形态。
bool testRootX86FloatAbiReturnFloat32Bit() {
  return runX86RootFloat32AbiCase(false, "demand-root-float-abi-x86-f32",
                                  "root_x86_float_f32") &&
         runX86RootFloat32AbiCase(true, "demand-root-float-abi-x86-f32-zext",
                                  "root_x86_float_f32_zext");
}

// 正例 3：返回前 fcmp 比较自身仍返回 double（FCmp 不计为消费）。
bool testRootX86FloatAbiReturnAllowsFcmpSelfCompare() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-fcmp", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_double_fcmp_self", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *positiveBlock =
      llvm::BasicBlock::Create(context, "positive", root);
  llvm::BasicBlock *zeroBlock =
      llvm::BasicBlock::Create(context, "zero", root);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", root);
  llvm::Value *raxEntry = nullptr;
  llvm::Value *result = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, doubleType, "root_fcmp_input");
    result = builder.CreateFMul(
        operand, llvm::ConstantFP::get(doubleType, 1.5), "root.fcmp.fmul");
    llvm::Value *compared = builder.CreateFCmpOGT(
        result, llvm::ConstantFP::get(doubleType, 0.0), "root.fcmp.self");
    builder.CreateCondBr(compared, positiveBlock, zeroBlock);
  }
  llvm::Value *positiveBits = nullptr;
  {
    llvm::IRBuilder<> builder(positiveBlock);
    positiveBits =
        builder.CreateBitCast(result, i64, "root.fcmp.positive.bits");
    builder.CreateBr(join);
  }
  llvm::Value *zeroBits = llvm::ConstantInt::get(i64, 0);
  {
    llvm::IRBuilder<> builder(zeroBlock);
    builder.CreateBr(join);
  }
  {
    llvm::IRBuilder<> builder(join);
    auto *phi = builder.CreatePHI(i64, 2, "root.fcmp.phi");
    phi->addIncoming(positiveBits, positiveBlock);
    phi->addIncoming(zeroBits, zeroBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, phi, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_double_fcmp_self", "ZMM0", 512,
      llvm::APInt::getLowBitsSet(512, 64),
      "fcmp self compare consumed the scalar float return source");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_double_fcmp_self", doubleType,
      "fcmp self compare float root did not rewrite to double");
  return ok && verifyOk(
                   module,
                   "module failed verifier after fcmp self compare float root");
}

void attachAArch64FloatOutputOnlyAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__aarch64_float_output_only_test";
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  for (unsigned index = 0; index < 4; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 4;
    output.MaxSize = 16;
    output.MetaType = "float";
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = "q" + std::to_string(index);
    output.Storage.Space = "register";
    abi.Outputs.push_back(output);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

bool runAArch64RootFloatAbiCase(bool isDouble, const char *moduleName,
                                const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachAArch64FloatOutputOnlyAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zType = llvm::IntegerType::get(context, 256);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *z0 =
      createRegisterGlobal(module, "z0", zType, 0x5000, 32);
  (void)createRegisterGlobal(module, "sp", i64, 0, 8);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit", root);
  llvm::Value *bits = nullptr;
  llvm::Type *bitsType = isDouble ? i64 : i32;
  {
    llvm::IRBuilder<> builder(entry);
    if (isDouble) {
      llvm::Value *operand = createDynamicScalarOperand(
          builder, module, doubleType, "root_aarch64_f64_input");
      llvm::Value *value = builder.CreateFMul(
          operand, llvm::ConstantFP::get(doubleType, 4.0),
          "root.aarch64.f64");
      bits = builder.CreateBitCast(value, i64, "root.aarch64.f64.bits");
    } else {
      llvm::Value *operand = createDynamicScalarOperand(
          builder, module, floatType, "root_aarch64_f32_input");
      llvm::Value *value = builder.CreateFMul(
          operand, llvm::ConstantFP::get(floatType, 2.0),
          "root.aarch64.f32");
      bits = builder.CreateBitCast(value, i32, "root.aarch64.f32.bits");
    }
    builder.CreateBr(exitBlock);
  }
  {
    llvm::IRBuilder<> builder(exitBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, z0,
        bitsType, isDouble ? 64 : 32, 0, bits, "z0.exit");
    builder.CreateRetVoid();
  }
  unsigned definedBits = isDouble ? 64 : 32;
  attachRootFloatFacts(*root, "z0", 256, definedBits);
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, functionName, "z0", 256,
      llvm::APInt::getLowBitsSet(256, definedBits),
      "AArch64 z0 float root did not get expected low live-out mask");
  ok &= rewriteAndCheckReturnType(
      module, functionName, isDouble ? doubleType : floatType,
      "AArch64 z0 128-bit float slot did not narrow to float/double");
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 z0 float root test");
}

// 正例 4：AArch64 z0（ABI 128 位浮点槽）在 64/32 位观察掩码下分别落在
// double 与 float。
bool testRootAArch64FloatAbiReturnZ0DoubleAndFloat() {
  return runAArch64RootFloatAbiCase(true,
                                    "demand-root-float-abi-aarch64-f64",
                                    "root_aarch64_double_return") &&
         runAArch64RootFloatAbiCase(false,
                                    "demand-root-float-abi-aarch64-f32",
                                    "root_aarch64_float_return");
}

// 负例 1：整型主返回真实写入 RAX 时，浮点返回互斥不触发。
bool testRootFloatAbiReturnDoesNotOverrideIntegerReturn() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-integer-mutex", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_integer_return_with_float_body", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit", root);
  llvm::Value *floatBits = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, doubleType, "root_mutex_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(doubleType, 4.0),
        "root.mutex.fmul");
    floatBits = builder.CreateBitCast(value, i64, "root.mutex.float.bits");
    builder.CreateBr(exitBlock);
  }
  {
    llvm::IRBuilder<> builder(exitBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, floatBits, "ZMM0.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax, i64,
        64, 0, llvm::ConstantInt::get(i64, 7), "RAX.exit");
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);
  attachRootFloatFacts(*root, "RAX", 64, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_integer_return_with_float_body", "RAX", 64,
      llvm::APInt::getAllOnes(64),
      "integer return root did not keep its RAX LiveOut");
  ok &= expectLiveOutMask(
      summary, "root_x86_integer_return_with_float_body", "ZMM0", 512,
      llvm::APInt(512, 0),
      "integer return root unexpectedly injected float ZMM0 LiveOut");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_integer_return_with_float_body", i64,
      "integer return root did not keep its integer return type");
  return ok &&
         verifyOk(module,
                  "module failed verifier after integer return mutex test");
}

// 负例 2：调用未知外部函数的 void 根函数（av_aes_ctr_free 形态）保持 void。
bool testRootFloatAbiReturnRejectsUnknownExternalVoidRoot() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-unknown-external", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *unknown =
      createVoidExternalDeclaration(module, "unknown_void_free_like");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_unknown_external_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::CallInst *call = builder.CreateCall(unknown);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *clobber = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0),
        "ZMM0.call_out.unknown", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, clobber, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_unknown_external_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "unknown external clobber created a float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_unknown_external_void", voidTy,
      "unknown external void root did not keep void return type");
  return ok &&
         verifyOk(module,
                  "module failed verifier after unknown external void root");
}

// 负例 3：混合出口路径里含已知非浮点外部调用 clobber（free）→ 保持 void。
bool testRootFloatAbiReturnRejectsMixedPathNonFloatClobber() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-mixed-clobber", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *condition = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_mixed_clobber_cond");
  llvm::Function *freeFn =
      createVoidExternalDeclaration(module, "free", {ptrType});
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_mixed_nonfloat_clobber", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *clobberBlock =
      llvm::BasicBlock::Create(context, "clobber", root);
  llvm::BasicBlock *floatBlock =
      llvm::BasicBlock::Create(context, "float", root);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", root);
  llvm::Value *raxEntry = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *take = builder.CreateLoad(i1, condition, "take");
    builder.CreateCondBr(take, clobberBlock, floatBlock);
  }
  llvm::Value *clobberOut = nullptr;
  {
    llvm::IRBuilder<> builder(clobberBlock);
    llvm::CallInst *freeCall =
        builder.CreateCall(freeFn, {llvm::ConstantPointerNull::get(ptrType)});
    notdec::bin2llvm::setNativeRegisterCallsiteId(*freeCall, 1);
    clobberOut = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        i64, 64, 0, llvm::ConstantInt::get(i64, 0), "ZMM0.call_out.free", 1);
    builder.CreateBr(join);
  }
  llvm::Value *floatBits = nullptr;
  {
    llvm::IRBuilder<> builder(floatBlock);
    llvm::Value *value = builder.CreateFMul(
        llvm::ConstantFP::get(doubleType, 2.5),
        llvm::ConstantFP::get(doubleType, 4.0), "root.mixed.fmul");
    floatBits = builder.CreateBitCast(value, i64, "root.mixed.bits");
    builder.CreateBr(join);
  }
  {
    llvm::IRBuilder<> builder(join);
    auto *phi = builder.CreatePHI(i64, 2, "root.mixed.phi");
    phi->addIncoming(clobberOut, clobberBlock);
    phi->addIncoming(floatBits, floatBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, phi, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_mixed_nonfloat_clobber", "ZMM0", 512,
      llvm::APInt(512, 0),
      "mixed exit path with free clobber created a float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_mixed_nonfloat_clobber", voidTy,
      "mixed exit path with free clobber did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after mixed non-float clobber test");
}

// 负例 4：sqrt 经 fmul 存 RAM（av_bmg_get 形态）→ 正向浮点叶已被消费，
// 保持 void。
bool testRootFloatAbiReturnRejectsConsumedSqrtStoredToRam() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-sqrt-ram", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *ram = new llvm::GlobalVariable(
      module, doubleType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_sqrt_ram_table");
  llvm::Function *sqrtFn = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::sqrt, {doubleType});
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_sqrt_fmul_ram_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *rootValue = builder.CreateCall(
        sqrtFn, {llvm::ConstantFP::get(doubleType, 4.0)}, "root.sqrt");
    llvm::Value *scaled = builder.CreateFMul(
        rootValue, llvm::ConstantFP::get(doubleType, 2.0), "root.sqrt.fmul");
    builder.CreateStore(scaled, ram);
    llvm::Value *bits =
        builder.CreateBitCast(rootValue, i64, "root.sqrt.bits");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, bits, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_sqrt_fmul_ram_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "consumed sqrt/fmul store-to-RAM created a float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_sqrt_fmul_ram_void", voidTy,
      "consumed sqrt/fmul void root did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after consumed sqrt store-to-RAM test");
}

// 负例 5：cos() 直接存 RAM（FUN_1c876 形态，同一调用点重复 call_out 中
// 一份进 exit、另一份被 store 到全局 RAM）→ 保持 void。分别覆盖 exit
// call_out 在前与 store call_out 在前的两种 IR 顺序，确认消费判定不依赖
// IR 指令顺序。
bool runCosStoredToRamCase(bool storeCallOutFirst, const char *moduleName,
                           const char *functionName) {
  llvm::LLVMContext context;
  llvm::Module module(moduleName, context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *ram = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_cos_ram_table");
  llvm::Function *cosFn = createVoidExternalDeclaration(module, "cos");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::CallInst *cosCall = builder.CreateCall(cosFn);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*cosCall, 1);
    llvm::Value *exitValue = nullptr;
    llvm::Value *storedValue = nullptr;
    if (storeCallOutFirst) {
      storedValue = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
          i64, 64, 0, llvm::ConstantInt::get(i64, 0),
          "ZMM0.call_out.cos.store", 1);
      exitValue = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
          i64, 64, 0, llvm::ConstantInt::get(i64, 0),
          "ZMM0.call_out.cos.exit", 1);
    } else {
      exitValue = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
          i64, 64, 0, llvm::ConstantInt::get(i64, 0),
          "ZMM0.call_out.cos.exit", 1);
      storedValue = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
          i64, 64, 0, llvm::ConstantInt::get(i64, 0),
          "ZMM0.call_out.cos.store", 1);
    }
    builder.CreateStore(storedValue, ram);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, exitValue, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, functionName, "ZMM0", 512,
      llvm::APInt(512, 0),
      "cos result stored to RAM (duplicate call_out) created a float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, functionName, voidTy,
      "cos stored-to-RAM void root did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after cos store-to-RAM void test");
}

bool testRootFloatAbiReturnRejectsCosStoredToRam() {
  return runCosStoredToRamCase(false, "demand-root-float-abi-cos-ram-exit-first",
                               "root_x86_cos_store_ram_void_exit_first") &&
         runCosStoredToRamCase(true, "demand-root-float-abi-cos-ram-store-first",
                               "root_x86_cos_store_ram_void_store_first");
}

// 负例 6：128 位向量写 ZMM0 出口（bitWidth=128）包裹真实 fmul float 正向叶
// → 严格标量宽度检查拒绝，保持 void（删掉 BitWidth 检查会真实落成 float）。
bool testRootFloatAbiReturnRejects128BitVectorZero() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-vector128", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i128 = llvm::IntegerType::get(context, 128);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_vector128_zero_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, floatType, "root_vector128_float_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(floatType, 2.0),
        "root.vector128.f32.fmul");
    llvm::Value *bits32 =
        builder.CreateBitCast(value, i32, "root.vector128.f32.bits");
    llvm::Value *wide =
        builder.CreateZExt(bits32, i128, "root.vector128.zext");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
        i128, 128, 0, wide, "ZMM0.exit.vector128");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 32);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_vector128_zero_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "128-bit vector exit wrapping fmul float created a scalar float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_vector128_zero_void", voidTy,
      "128-bit vector fmul void root did not keep void return type");
  return ok &&
         verifyOk(module,
                  "module failed verifier after 128-bit vector zero test");
}

void attachSt0OnlyFloatAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__st0_only_float_abi";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 10;
  output.MaxSize = 10;
  output.MetaType = "float";
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "ST0";
  abi.Outputs.push_back(output);
  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "ST0";
  abi.Effects.push_back(killed);
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 负例 7a：主浮点输出槽是 x87 ST0 时跳过，不触发 ST0 返回初始化。
bool testRootFloatAbiReturnSkipsSt0() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-st0", context);
  module.setDataLayout("e-p:64:64");
  attachSt0OnlyFloatAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i80 = llvm::IntegerType::get(context, 80);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  (void)createRegisterGlobal(module, "RSP", i64, 0, 8);
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "root_x86_st0_only",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *value = builder.CreateFMul(
        llvm::ConstantFP::get(doubleType, 2.5),
        llvm::ConstantFP::get(doubleType, 4.0), "root.st0.fmul");
    llvm::Value *bits =
        builder.CreateBitCast(value, i64, "root.st0.bits");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, st0, i64,
        64, 0, bits, "ST0.exit");
    builder.CreateRetVoid();
  }
  // definedBits=64：若删掉 ST0 skip，低 64 位 must-def 会真实落 64 位
  // LiveOut，测试才能捕获回归。
  attachRootFloatFacts(*root, "ST0", 80, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_st0_only", "ST0", 80, llvm::APInt(80, 0),
      "x87 ST0 primary float output slot was not skipped");
  return ok &&
         verifyOk(module, "module failed verifier after x87 ST0 skip test");
}

void attachX86FloatOutputOnlyAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__x86_float_output_only_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  notdec::bin2llvm::NativeAbiParamEntry floatOutput;
  floatOutput.MinSize = 4;
  floatOutput.MaxSize = 8;
  floatOutput.MetaType = "float";
  floatOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  floatOutput.Storage.Name = "XMM0_Qa";
  abi.Outputs.push_back(floatOutput);
  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "XMM0";
  abi.Effects.push_back(killed);
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 负例 7b：Options.Sound = true 时关闭默认模式浮点根返回回退。使用无整型
// 输出槽的浮点 ABI，保证删掉 !Options.Sound 后浮点回退会真实触发。
bool testRootFloatAbiReturnSkipsSoundMode() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-sound", context);
  module.setDataLayout("e-p:64:64");
  attachX86FloatOutputOnlyAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_sound_float_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit", root);
  llvm::Value *bits = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *value = builder.CreateFMul(
        llvm::ConstantFP::get(doubleType, 2.5),
        llvm::ConstantFP::get(doubleType, 4.0), "root.sound.fmul");
    bits = builder.CreateBitCast(value, i64, "root.sound.bits");
    builder.CreateBr(exitBlock);
  }
  {
    llvm::IRBuilder<> builder(exitBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, bits, "ZMM0.exit");
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);
  notdec::bin2llvm::NativeRegisterDemandOptions options;
  options.Sound = true;
  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_sound_float_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "Options.Sound=true unexpectedly enabled default float root fallback");
  return ok &&
         verifyOk(module,
                  "module failed verifier after sound mode float root test");
}

// 负例 8：64 位 bit-0 exit 的高 32 位含非零常量与 32 位 float 叶混合 →
// valueHighBitsProvablyZero 不能证明高 32 位为零，不得落成 float，只能走
// 64 位 double 落点（B2/B1 回归）。
bool testRootFloatAbiReturnRejectsDirtyHigh32On64BitExit() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-dirty-high32", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *cond = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_dirty_high32_cond");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_dirty_high32_f32", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, floatType, "root_dirty_high32_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(floatType, 2.0),
        "root.dirty.f32.fmul");
    llvm::Value *bits32 =
        builder.CreateBitCast(value, i32, "root.dirty.f32.bits");
    llvm::Value *low64 =
        builder.CreateZExt(bits32, i64, "root.dirty.low.zext");
    llvm::Value *highConstant =
        llvm::ConstantInt::get(i64, 0x3ff0000000000000ULL);
    llvm::Value *takeLow =
        builder.CreateLoad(i1, cond, "root.dirty.take_low");
    llvm::Value *selected = builder.CreateSelect(
        takeLow, low64, highConstant, "root.dirty.select");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, selected, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_dirty_high32_f32", "ZMM0", 512,
      llvm::APInt::getLowBitsSet(512, 64),
      "dirty high32 mixed with float32 leaf wrongly landed on 32-bit float");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_dirty_high32_f32", doubleType,
      "dirty high32 mixed with float32 leaf did not fall back to double");
  return ok &&
         verifyOk(module,
                  "module failed verifier after dirty high32 regression test");
}

// 负例 9：32 位 exit 包裹 trunc(bitcast(fmul double)) → 正向叶是 64 位
// double，不能用 allBitZeroExits32 短路落成 float，保持 void（B1 回归）。
bool testRootFloatAbiReturnRejects32BitTruncOfDouble() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-trunc-double", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_trunc_double_to_i32", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, doubleType, "root_trunc_double_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(doubleType, 4.0),
        "root.trunc.f64");
    llvm::Value *bits64 =
        builder.CreateBitCast(value, i64, "root.trunc.f64.bits");
    llvm::Value *bits32 =
        builder.CreateTrunc(bits64, i32, "root.trunc.i32");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i32,
        32, 0, bits32, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 32);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_trunc_double_to_i32", "ZMM0", 512,
      llvm::APInt(512, 0),
      "32-bit exit truncating a double leaf wrongly landed on float");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_trunc_double_to_i32", voidTy,
      "32-bit trunc of double root did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after 32-bit trunc double test");
}

// 负例 10：32 位 bit-0 exit + 有效非零 [32:64) 分段出口（被切分的 double）
// → 保守放弃整个浮点回退，保持 void（B1 分段回归）。
bool testRootFloatAbiReturnRejectsSplitDoubleSegmentedExit() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-segmented", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_split_double_segmented", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, floatType, "root_split_f32_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(floatType, 2.0),
        "root.split.f32.fmul");
    llvm::Value *bits32 =
        builder.CreateBitCast(value, i32, "root.split.f32.bits");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i32,
        32, 0, bits32, "ZMM0.exit.low");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i32,
        32, 32, llvm::ConstantInt::get(i32, 0x3ff00000),
        "ZMM0.exit.high");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_split_double_segmented", "ZMM0", 512,
      llvm::APInt(512, 0),
      "segmented nonzero high32 exit wrongly landed on 32-bit float");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_split_double_segmented", voidTy,
      "split double segmented exit root did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after segmented high32 test");
}

// 负例 11：fmul double -> bitcast -> phi -> store RAM（经 PHI 消费）→ 正向
// 浮点叶已被消费，void 根函数保持 void（M1 回归）。
bool testRootFloatAbiReturnRejectsPhiConsumedFmulDouble() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-phi-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *cond = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_phi_cond");
  auto *ram = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_phi_ram_table");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_phi_consumed_f64_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *compute =
      llvm::BasicBlock::Create(context, "compute", root);
  llvm::BasicBlock *zero =
      llvm::BasicBlock::Create(context, "zero", root);
  llvm::BasicBlock *join = llvm::BasicBlock::Create(context, "join", root);
  llvm::Value *raxEntry = nullptr;
  llvm::Value *phiBits = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *take = builder.CreateLoad(i1, cond, "root.phi.take");
    builder.CreateCondBr(take, compute, zero);
  }
  {
    llvm::IRBuilder<> builder(compute);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, doubleType, "root_phi_double_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(doubleType, 2.0),
        "root.phi.fmul");
    phiBits = builder.CreateBitCast(value, i64, "root.phi.bits");
    builder.CreateBr(join);
  }
  {
    llvm::IRBuilder<> builder(zero);
    builder.CreateBr(join);
  }
  {
    llvm::IRBuilder<> builder(join);
    auto *phi = builder.CreatePHI(i64, 2, "root.phi");
    phi->addIncoming(phiBits, compute);
    phi->addIncoming(llvm::ConstantInt::get(i64, 0), zero);
    builder.CreateStore(phi, ram);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, phi, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_phi_consumed_f64_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "fmul double consumed through phi store-to-RAM created float return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_phi_consumed_f64_void", voidTy,
      "phi-consumed fmul double void root did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after phi-consumed fmul test");
}

// 正例 5：64 位 exit 含 32 位 float 叶且高 32 位不可静态证零（freeze 包裹
// zext），但入口高 32 位全 1、低 32 位 0（entryHighFullyUnwritten）→ 允许
// 按 32 位 float 落点。
bool testRootFloatAbiReturnEntryHighFullyUnwrittenLandsFloat() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-entry-high-unwritten", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_entry_high_unwritten_f32", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit", root);
  llvm::Value *raxEntry = nullptr;
  llvm::Value *bits32 = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, floatType, "root_entry_high_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(floatType, 2.0),
        "root.entry_high.fmul");
    bits32 = builder.CreateBitCast(value, i32, "root.entry_high.f32.bits");
    builder.CreateBr(exitBlock);
  }
  {
    llvm::IRBuilder<> builder(exitBlock);
    llvm::Value *wide = builder.CreateZExt(bits32, i64, "root.entry_high.zext");
    llvm::Value *frozen =
        builder.CreateFreeze(wide, "root.entry_high.freeze");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, frozen, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  llvm::APInt high32 = llvm::APInt::getLowBitsSet(512, 64) ^
                       llvm::APInt::getLowBitsSet(512, 32);
  overrideRegisterSummaryMasks(*root, "ZMM0", llvm::APInt(512, 0), high32,
                               llvm::APInt::getLowBitsSet(512, 32));

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_entry_high_unwritten_f32", "ZMM0", 512,
      llvm::APInt::getLowBitsSet(512, 32),
      "entry-high-fully-unwritten 64-bit exit did not land on 32-bit float");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_entry_high_unwritten_f32", floatType,
      "entry-high-fully-unwritten root did not rewrite to float");
  return ok && verifyOk(
                   module,
                   "module failed verifier after entry-high-unwritten test");
}

// 消费负例 1：fmul double 叶经 Select 汇聚后被 store 到全局 RAM → 保持 void。
bool testRootFloatAbiReturnRejectsSelectConsumedFmulDouble() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-select-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i1 = llvm::Type::getInt1Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *cond = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_select_cond");
  auto *ram = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_select_ram_table");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_select_consumed_f64_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, doubleType, "root_select_double_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(doubleType, 2.0),
        "root.select.fmul");
    llvm::Value *bits = builder.CreateBitCast(value, i64, "root.select.bits");
    llvm::Value *take = builder.CreateLoad(i1, cond, "root.select.take");
    llvm::Value *selected = builder.CreateSelect(
        take, bits, llvm::ConstantInt::get(i64, 0), "root.select.value");
    builder.CreateStore(selected, ram);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, selected, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_select_consumed_f64_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "select-consumed fmul double created a float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_select_consumed_f64_void", voidTy,
      "select-consumed fmul double void root did not keep void return type");
  return ok &&
         verifyOk(module,
                  "module failed verifier after select-consumed fmul test");
}

// 消费负例 2：fmul float 叶被 FPExt 提升消费 → 保持 void。
bool testRootFloatAbiReturnRejectsFPExtConsumedFmulFloat() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-fpext-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  auto *ram = new llvm::GlobalVariable(
      module, doubleType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "root_fpext_ram_table");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_fpext_consumed_f32_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, floatType, "root_fpext_float_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(floatType, 2.0), "root.fpext.fmul");
    llvm::Value *bits = builder.CreateBitCast(value, i32, "root.fpext.bits");
    llvm::Value *extended =
        builder.CreateFPExt(value, doubleType, "root.fpext.extended");
    builder.CreateStore(extended, ram);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i32,
        32, 0, bits, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 32);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_fpext_consumed_f32_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "FPExt-consumed fmul float created a float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_fpext_consumed_f32_void", voidTy,
      "FPExt-consumed fmul float void root did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after FPExt-consumed fmul test");
}

// 消费负例 3：fmul double 叶同一 SSA 值经 bitcast 传入 CallIn 边界 →
// 保持 void。
bool testRootFloatAbiReturnRejectsCallInConsumedFmulDouble() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-callin-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidTy = llvm::Type::getVoidTy(context);
  auto *voidType = llvm::FunctionType::get(voidTy, {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *helper =
      createVoidExternalDeclaration(module, "root_callin_helper");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_callin_consumed_f64_void", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::Value *operand = createDynamicScalarOperand(
        builder, module, doubleType, "root_callin_double_input");
    llvm::Value *value = builder.CreateFMul(
        operand, llvm::ConstantFP::get(doubleType, 2.0),
        "root.callin.fmul");
    llvm::Value *exitBits =
        builder.CreateBitCast(value, i64, "root.callin.exit.bits");
    llvm::Value *callBits =
        builder.CreateBitCast(value, i64, "root.callin.call.bits");
    llvm::CallInst *helperCall = builder.CreateCall(helper);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*helperCall, 2);
    llvm::IRBuilder<> callInBuilder(helperCall);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callInBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn,
        rdi, i64, 64, 0, callBits, "RDI.call_in", 2);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, exitBits, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_callin_consumed_f64_void", "ZMM0", 512,
      llvm::APInt(512, 0),
      "CallIn-consumed fmul double created a float ABI return");
  ok &= rewriteAndCheckReturnType(
      module, "root_x86_callin_consumed_f64_void", voidTy,
      "CallIn-consumed fmul double void root did not keep void return type");
  return ok && verifyOk(
                   module,
                   "module failed verifier after CallIn-consumed fmul test");
}

// 负例（优先级）：外部原型显式 ReturnSlots=[{"ZMM0",64}] 优先于
// TypedReturn=Float，返回槽宽度 64 应落 double 而不是 float。
bool testRootFloatAbiReturnExplicitReturnSlotWidthOverTypedFloat() {
  llvm::LLVMContext context;
  llvm::Module module("demand-root-float-abi-return-slot-width", context);
  module.setDataLayout("e-p:64:64");
  attachFloatExternalReturnTestAbi(module);
  auto *i32 = llvm::Type::getInt32Ty(context);
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *doubleType = llvm::Type::getDoubleTy(context);
  auto *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  (void)createRegisterGlobal(module, "RSP");
  llvm::Function *external = createVoidExternalDeclaration(
      module, "explicit_zmm_float_ret");
  llvm::Function *root = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "root_x86_return_slot_width_double", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", root);
  {
    llvm::IRBuilder<> builder(entry);
    llvm::Value *raxEntry = createSuppressedIntegerEntry(builder, rax);
    llvm::CallInst *call = builder.CreateCall(external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *callOut = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        i32, 32, 0, llvm::ConstantInt::get(i32, 0), "ZMM0.call_out", 1);
    llvm::Value *wide = builder.CreateZExt(callOut, i64, "root.slot.zext");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0, i64,
        64, 0, wide, "ZMM0.exit");
    createSuppressedIntegerExit(builder, rax, raxEntry);
    builder.CreateRetVoid();
  }
  attachRootFloatFacts(*root, "ZMM0", 512, 64);
  notdec::bin2llvm::NativeRegisterDemandOptions options;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.TypedReturn = notdec::bin2llvm::NativeExternalPrototype::ValueType::Float;
  prototype.ReturnSlots.push_back({"ZMM0", 64});
  options.ExternalPrototypes["explicit_zmm_float_ret"] = prototype;

  notdec::bin2llvm::NativeRegisterDemandSummary summary =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, options);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  bool ok = expectLiveOutMask(
      summary, "root_x86_return_slot_width_double", "ZMM0", 512,
      llvm::APInt::getLowBitsSet(512, 64),
      "ReturnSlots width 64 did not take precedence over TypedReturn=Float");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = options.ExternalPrototypes;
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module, rewriteOptions);
  llvm::Function *rewritten =
      module.getFunction("root_x86_return_slot_width_double");
  ok &= expect(rewritten != nullptr && rewritten->getReturnType() == doubleType,
               "ReturnSlots width 64 root did not rewrite to double");
  return ok && verifyOk(
                   module,
                   "module failed verifier after return slot width test");
}

bool moduleHasInstructionMetadataNamed(const llvm::Module &module,
                                       llvm::StringRef name) {
  for (const llvm::Function &function : module) {
    for (const llvm::Instruction &inst : llvm::instructions(function)) {
      if (inst.getMetadata(name) != nullptr) {
        return true;
      }
    }
  }
  return false;
}

bool preservesMetadataMentionsRegister(const llvm::Module &module,
                                       llvm::StringRef reg) {
  for (const llvm::Function &function : module) {
    for (const llvm::Instruction &inst : llvm::instructions(function)) {
      llvm::MDNode *node =
          inst.getMetadata("notdec.callsite_preserves_hint");
      if (node == nullptr) {
        continue;
      }
      for (const llvm::MDOperand &operand : node->operands()) {
        auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
        if (entry == nullptr || entry->getNumOperands() < 2) {
          continue;
        }
        auto *name = llvm::dyn_cast_or_null<llvm::MDString>(
            entry->getOperand(0).get());
        if (name != nullptr && name->getString() == reg) {
          return true;
        }
      }
    }
  }
  return false;
}

bool preservesMetadataOverlapsBitRange(const llvm::Module &module,
                                       llvm::StringRef reg, unsigned offset,
                                       unsigned width) {
  for (const llvm::Function &function : module) {
    for (const llvm::Instruction &inst : llvm::instructions(function)) {
      llvm::MDNode *node =
          inst.getMetadata("notdec.callsite_preserves_hint");
      if (node == nullptr) {
        continue;
      }
      for (const llvm::MDOperand &operand : node->operands()) {
        auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
        if (entry == nullptr || entry->getNumOperands() < 2) {
          continue;
        }
        auto *name = llvm::dyn_cast_or_null<llvm::MDString>(
            entry->getOperand(0).get());
        if (name == nullptr || name->getString() != reg) {
          continue;
        }
        auto *widthValue = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
            entry->getOperand(1).get());
        auto *widthConstant =
            widthValue != nullptr
                ? llvm::dyn_cast<llvm::ConstantInt>(widthValue->getValue())
                : nullptr;
        if (widthConstant == nullptr) {
          continue;
        }
        unsigned entryWidth =
            static_cast<unsigned>(widthConstant->getZExtValue());
        unsigned entryOffset = 0;
        if (entry->getNumOperands() >= 3) {
          auto *offsetValue =
              llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
                  entry->getOperand(2).get());
          auto *offsetConstant =
              offsetValue != nullptr
                  ? llvm::dyn_cast<llvm::ConstantInt>(offsetValue->getValue())
                  : nullptr;
          if (offsetConstant != nullptr) {
            entryOffset =
                static_cast<unsigned>(offsetConstant->getZExtValue());
          }
        }
        if (entryWidth != 0 && entryOffset < offset + width &&
            offset < entryOffset + entryWidth) {
          return true;
        }
      }
    }
  }
  return false;
}

bool valueDependsOnValue(const llvm::Value *root, const llvm::Value *target,
                         std::set<const llvm::Value *> &visited) {
  if (root == nullptr) {
    return false;
  }
  if (root == target) {
    return true;
  }
  if (!visited.insert(root).second) {
    return false;
  }
  const auto *user = llvm::dyn_cast<llvm::User>(root);
  if (user == nullptr) {
    return false;
  }
  for (const llvm::Use &operand : user->operands()) {
    if (valueDependsOnValue(operand.get(), target, visited)) {
      return true;
    }
  }
  return false;
}

bool valueDependsOnValue(const llvm::Value *root, const llvm::Value *target) {
  std::set<const llvm::Value *> visited;
  return valueDependsOnValue(root, target, visited);
}

bool valueContainsConstant(const llvm::Value *root, uint64_t expected,
                           std::set<const llvm::Value *> &visited) {
  if (root == nullptr) {
    return false;
  }
  if (const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(root)) {
    const llvm::APInt &value = constant->getValue();
    if (value.getBitWidth() <= 64 &&
        value.getZExtValue() == expected) {
      return true;
    }
    return false;
  }
  if (!visited.insert(root).second) {
    return false;
  }
  const auto *user = llvm::dyn_cast<llvm::User>(root);
  if (user == nullptr) {
    return false;
  }
  for (const llvm::Use &operand : user->operands()) {
    if (valueContainsConstant(operand.get(), expected, visited)) {
      return true;
    }
  }
  return false;
}

bool valueContainsConstant(const llvm::Value *root, uint64_t expected) {
  std::set<const llvm::Value *> visited;
  return valueContainsConstant(root, expected, visited);
}

bool valueDependsOnRegisterRead(
    const llvm::Value *root, const llvm::GlobalVariable *global,
    std::set<const llvm::Value *> &visited) {
  if (root == nullptr) {
    return false;
  }
  if (!visited.insert(root).second) {
    return false;
  }
  if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(root)) {
    if (load->getPointerOperand()->stripPointerCasts() == global) {
      return true;
    }
  }
  if (const auto *call = llvm::dyn_cast<llvm::CallBase>(root)) {
    if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
            partial = notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
      if (partial->Global == global) {
        return true;
      }
    }
  }
  const auto *user = llvm::dyn_cast<llvm::User>(root);
  if (user == nullptr) {
    return false;
  }
  for (const llvm::Use &operand : user->operands()) {
    if (valueDependsOnRegisterRead(operand.get(), global, visited)) {
      return true;
    }
  }
  return false;
}

bool valueDependsOnRegisterRead(const llvm::Value *root,
                                const llvm::GlobalVariable *global) {
  std::set<const llvm::Value *> visited;
  return valueDependsOnRegisterRead(root, global, visited);
}

const llvm::StoreInst *findStoreToGlobal(const llvm::Function &function,
                                         const llvm::GlobalVariable *global) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand()->stripPointerCasts() == global) {
        return store;
      }
    }
  }
  return nullptr;
}

bool summaryRegisterMaskIsZero(const llvm::Function &function,
                               llvm::StringRef unit,
                               llvm::StringRef prefix) {
  llvm::MDNode *summary = function.getMetadata("notdec.register.summary");
  if (summary == nullptr) {
    return false;
  }
  for (const llvm::MDOperand &operand : summary->operands()) {
    auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
    if (node == nullptr) {
      continue;
    }
    bool matchesUnit = false;
    bool sawMask = false;
    for (const llvm::MDOperand &field : node->operands()) {
      auto *text = llvm::dyn_cast_or_null<llvm::MDString>(field.get());
      if (text == nullptr) {
        continue;
      }
      llvm::StringRef value = text->getString();
      if (value.consume_front("name=")) {
        matchesUnit = value == unit;
        continue;
      }
      if (value.consume_front(prefix)) {
        sawMask = true;
        if (value.consume_front("0x")) {
          llvm::APInt parsed;
          if (!value.getAsInteger(16, parsed)) {
            return parsed.isZero();
          }
        }
        return value == "0";
      }
    }
    if (matchesUnit && !sawMask) {
      return false;
    }
  }
  return false;
}

// 正例 1：间接调用 preserves R10/RDI + returns RAX，完整 Phase 1+2+3 后
// 残留寄存器读为 0，R10 直通调用前局部值，RDI 成为形参并直通，RAX 从调用
// 返回值取出。
bool testIndirectCallPreservesHintEndToEnd() {
  llvm::LLVMContext context;
  llvm::Module module("demand-indirect-preserves", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "preserves_sink");
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *functionPointer = new llvm::GlobalVariable(
      module, pointerType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "preserves_indirect_fp");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "preserve_indirect_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, r10, llvm::ConstantInt::get(i64, 0x1234), "R10");
  builder.CreateCall(voidType, functionPointer, {});
  llvm::Value *r10After = loadRegister(builder, r10, "R10", "r10.after");
  llvm::Value *rdiAfter = loadRegister(builder, rdi, "RDI", "rdi.after");
  llvm::Value *raxAfter = loadRegister(builder, rax, "RAX", "rax.after");
  llvm::Value *sum = builder.CreateAdd(r10After, rdiAfter, "sum.rd");
  sum = builder.CreateAdd(sum, raxAfter, "sum.rdx");
  builder.CreateStore(sum, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "preserve_indirect_caller";
  hint.Block = "entry";
  hint.Indirect = true;
  hint.Occurrence = 0;
  hint.Returns = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RAX", 64}};
  hint.Preserves = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"R10", 0}, {"RDI", 0}};

  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(
      moduleHasInstructionMetadataNamed(
          module, "notdec.callsite_preserves_hint"),
      "Phase 1 did not attach callsite preserves metadata");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("preserve_indirect_caller");
  ok &= expect(caller != nullptr, "preserve indirect caller disappeared");
  if (caller == nullptr) {
    return false;
  }
  ok &= expect(countRegisterReadsOfGlobal(*caller, r10) == 0 &&
                   countRegisterReadsOfGlobal(*caller, rdi) == 0 &&
                   countRegisterReadsOfGlobal(*caller, rax) == 0,
               "indirect preserves left residual register reads");
  ok &= expect(caller->arg_size() == 1,
               "preserved RDI did not become a function parameter");
  const llvm::CallBase *rewrittenCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr &&
        call->getCalledOperand()->stripPointerCasts() == functionPointer) {
      rewrittenCall = call;
      break;
    }
  }
  ok &= expect(rewrittenCall != nullptr,
               "rewritten indirect call disappeared");
  if (rewrittenCall != nullptr) {
    ok &= expect(rewrittenCall->getType() == i64,
                 "indirect call RAX return slot not extracted as i64");
  }
  const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
  if (sinkStore != nullptr) {
    const llvm::Value *value = sinkStore->getValueOperand();
    ok &= expect(rewrittenCall != nullptr &&
                     valueDependsOnValue(value, rewrittenCall),
                 "sink value does not use indirect call return");
    ok &= expect(!caller->arg_empty() &&
                     valueDependsOnValue(value, caller->getArg(0)),
                 "sink value does not use preserved RDI parameter");
    ok &= expect(valueContainsConstant(value, 0x1234),
                 "sink value lost preserved R10 pre-call value");
  } else {
    ok &= expect(false, "preserves sink store disappeared");
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint"),
               "!notdec.callsite_preserves_hint survived finalize");
  return ok && verifyOk(
                   module,
                   "module failed verifier after indirect preserves test");
}

// 正例 2：声明级 functions[].preserves 经内部包装函数尾调用自动传播。
bool testFunctionPreservesDeclaredCalleeThroughWrapper() {
  llvm::LLVMContext context;
  llvm::Module module("demand-function-preserves-wrapper", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  (void)createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "wrapper_preserves_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *asmFrag = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "asm_frag", module);
  auto *wrapperSink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "wrapper_preserves_entry_sink");
  llvm::Function *wrapper = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "preserves_wrapper",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapper));
    llvm::Value *entryR10 = loadRegister(builder, r10, "R10", "wrapper.r10");
    builder.CreateStore(entryR10, wrapperSink);
    llvm::CallInst *tail = builder.CreateCall(asmFrag);
    tail->setTailCall(true);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "preserves_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 0x55), "R10");
    builder.CreateCall(wrapper);
    llvm::Value *after = loadRegister(builder, r10, "R10", "r10.after");
    builder.CreateStore(after, sink);
    builder.CreateRetVoid();
  }

  std::map<std::string, std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>>
      functionPreserves;
  functionPreserves["asm_frag"] = {
      {"R10", 64}, {"RDX", 64}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.FunctionPreserves = functionPreserves;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  llvm::Function *summaryWrapper = module.getFunction("preserves_wrapper");
  bool ok = expect(summaryWrapper != nullptr, "wrapper disappeared");
  if (summaryWrapper == nullptr) {
    return false;
  }
  ok &= expect(summaryRegisterMaskIsZero(
                   *summaryWrapper, "R10", "may_be_defined_mask="),
               "wrapper MayBeDefined[R10] summary is not zero");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.FunctionPreserves = functionPreserves;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  const auto *wrapperFacts = functionFacts(demand, "preserves_wrapper");
  ok &= expect(wrapperFacts != nullptr, "wrapper demand facts missing");
  if (wrapperFacts != nullptr) {
    const auto *r10Facts = registerFacts(*wrapperFacts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->MayBeDefined, 64, 0),
                 "wrapper demand MayBeDefined[R10] is not zero");
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.FunctionPreserves = functionPreserves;
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("preserves_caller");
  ok &= expect(caller != nullptr, "preserves caller disappeared");
  if (caller != nullptr) {
    ok &= expect(countRegisterReadsOfGlobal(*caller, r10) == 0,
                 "caller kept residual R10 read after wrapper preserves");
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
    ok &= expect(sinkStore != nullptr &&
                     valueContainsConstant(sinkStore->getValueOperand(),
                                           0x55),
                 "caller did not receive pre-call R10 value through wrapper");
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint"),
               "!notdec.callsite_preserves_hint survived finalize");
  return ok && verifyOk(
                   module,
                   "module failed verifier after wrapper preserves test");
}

// 正例 3：部分位宽 preserves 只让被声明的低 32 位直通 pre，高 32 位仍
// 保守落 clobber_read。
bool testIndirectCallPreservesPartialWidth() {
  llvm::LLVMContext context;
  llvm::Module module("demand-indirect-preserves-partial", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *sinkLow = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_sink_low");
  auto *sinkHigh = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_sink_high");
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *functionPointer = new llvm::GlobalVariable(
      module, pointerType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_indirect_fp");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "preserve_partial_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, r10,
                llvm::ConstantInt::get(i64, 0x1122334455667788ULL), "R10");
  builder.CreateCall(voidType, functionPointer, {});
  llvm::Value *after = loadRegister(builder, r10, "R10", "r10.after");
  llvm::Value *low =
      builder.CreateAnd(after, llvm::ConstantInt::get(i64, 0xffffffffULL),
                        "r10.low");
  llvm::Value *high =
      builder.CreateLShr(after, llvm::ConstantInt::get(i64, 32), "r10.high");
  builder.CreateStore(low, sinkLow);
  builder.CreateStore(high, sinkHigh);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "preserve_partial_caller";
  hint.Block = "entry";
  hint.Indirect = true;
  hint.Occurrence = 0;
  hint.Preserves = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"R10", 32}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(
      moduleHasInstructionMetadataNamed(
          module, "notdec.callsite_preserves_hint"),
      "Phase 1 did not attach partial preserves metadata");
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    for (const auto &[node, bits] : demand.CallOutObserved) {
      llvm::errs() << "CALL_OUT_OBSERVED " << maskHex(bits) << "\n";
    }
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = localOptions.CallsiteHints;
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("preserve_partial_caller");
  ok &= expect(caller != nullptr, "partial preserves caller disappeared");
  if (caller != nullptr) {
    ok &= expect(countRegisterReadsOfGlobal(*caller, r10) > 0,
                 "partial preserves optimistically removed high clobber read");
    const llvm::StoreInst *lowStore = findStoreToGlobal(*caller, sinkLow);
    const llvm::StoreInst *highStore = findStoreToGlobal(*caller, sinkHigh);
    ok &= expect(lowStore != nullptr && highStore != nullptr,
                 "partial preserves sink stores disappeared");
    if (lowStore != nullptr) {
      const llvm::Value *lowValue = lowStore->getValueOperand();
      ok &= expect(!valueDependsOnRegisterRead(lowValue, r10) &&
                       valueContainsConstant(lowValue, 0x55667788ULL),
                   "low 32 bits did not pass through pre value");
    }
    if (highStore != nullptr) {
      const llvm::Value *highValue = highStore->getValueOperand();
      ok &= expect(valueDependsOnRegisterRead(highValue, r10) &&
                       !valueContainsConstant(highValue, 0x11223344ULL),
                   "high 32 bits were optimistically treated as preserved");
    }
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint"),
               "!notdec.callsite_preserves_hint survived finalize");
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial preserves test");
}

// 负例 4：已定义内部 callee 上的 callsite preserves 必须被忽略，绝不能
// 覆盖静态 MayBeDefined；caller 应观察到 callee 写入的 42 而非调用前旧值。
bool testDefinedInternalCalleePreservesHintIgnored() {
  llvm::LLVMContext context;
  llvm::Module module("demand-preserves-defined-callee", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "defined_callee_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "defined_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 42), "R10");
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "defined_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 7), "R10");
    builder.CreateCall(callee);
    llvm::Value *after = loadRegister(builder, r10, "R10", "r10.after");
    builder.CreateStore(after, sink);
    builder.CreateRetVoid();
  }
  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "defined_caller";
  hint.Callee = "defined_callee";
  hint.Block = "entry";
  hint.Occurrence = 0;
  hint.Preserves = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"R10", 64}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(
      !moduleHasInstructionMetadataNamed(
          module, "notdec.callsite_preserves_hint"),
      "defined internal callee preserves hint was attached");
  llvm::Function *summaryCallee = module.getFunction("defined_callee");
  ok &= expect(summaryCallee != nullptr &&
                   !summaryRegisterMaskIsZero(
                       *summaryCallee, "R10", "may_be_defined_mask="),
               "defined callee MayBeDefined[R10] was overridden to zero");
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.CallsiteHints = {hint};
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  const auto *calleeFacts = functionFacts(demand, "defined_callee");
  ok &= expect(calleeFacts != nullptr, "defined callee demand facts missing");
  if (calleeFacts != nullptr) {
    const auto *r10Facts = registerFacts(*calleeFacts, "R10");
    ok &= expect(r10Facts != nullptr &&
                     maskEquals(r10Facts->MayBeDefined, 64, ~0ULL),
                 "defined callee demand MayBeDefined[R10] was overwritten");
  }
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("defined_caller");
  callee = module.getFunction("defined_callee");
  ok &= expect(caller != nullptr && callee != nullptr,
               "defined caller/callee disappeared");
  if (caller != nullptr) {
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
    ok &= expect(sinkStore != nullptr,
                 "defined caller sink store disappeared");
    if (sinkStore != nullptr) {
      const llvm::Value *value = sinkStore->getValueOperand();
      ok &= expect(!valueContainsConstant(value, 7),
                   "caller received stale pre-call R10 value 7");
      ok &= expect(valueContainsConstant(value, 42) ||
                       valueDependsOnValue(value, callee),
                   "caller did not receive callee R10 definition 42");
    }
  }
  if (callee != nullptr) {
    bool saw42 = false;
    for (const llvm::Instruction &inst : llvm::instructions(*callee)) {
      if (valueContainsConstant(&inst, 42)) {
        saw42 = true;
        break;
      }
    }
    ok &= expect(saw42,
                 "defined callee no longer returns statically defined 42");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after defined callee preserves test");
}

// 正例 5：真正的快照 metadata-only 重跑。Phase 1 把 !notdec.callsite_*
// 提示固化到调用指令后，Phase 2/3 在 CallsiteHints/FunctionPreserves 均为空
// 时仍恢复完全一致的保留/返回语义，最终 0 残留读且临时 metadata 清理干净。
bool testCallsitePreservesMetadataOnlySnapshotRerun() {
  llvm::LLVMContext context;
  llvm::Module module("demand-preserves-snapshot", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "snapshot_preserves_sink");
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *functionPointer = new llvm::GlobalVariable(
      module, pointerType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "snapshot_preserves_fp");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "snapshot_preserves_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 0x1234), "R10");
    builder.CreateCall(voidType, functionPointer, {});
    llvm::Value *r10After = loadRegister(builder, r10, "R10", "r10.after");
    llvm::Value *rdiAfter = loadRegister(builder, rdi, "RDI", "rdi.after");
    llvm::Value *raxAfter = loadRegister(builder, rax, "RAX", "rax.after");
    llvm::Value *sum = builder.CreateAdd(r10After, rdiAfter, "sum.snapshot");
    sum = builder.CreateAdd(sum, raxAfter, "sum.snapshot.rax");
    builder.CreateStore(sum, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "snapshot_preserves_caller";
  hint.Block = "entry";
  hint.Indirect = true;
  hint.Occurrence = 0;
  hint.Returns = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RAX", 64}};
  hint.Preserves = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"R10", 0}, {"RDI", 0}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(
      moduleHasInstructionMetadataNamed(
          module, "notdec.callsite_preserves_hint"),
      "Phase 1 did not attach snapshot preserves metadata");
  ok &= expect(preservesMetadataMentionsRegister(module, "R10") &&
                   preservesMetadataMentionsRegister(module, "RDI") &&
                   !preservesMetadataMentionsRegister(module, "RAX"),
               "snapshot preserves metadata did not record effective R10/RDI");

  // Snapshot rerun: both CallsiteHints and FunctionPreserves stay empty.
  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  ok &= expect(demand.IrUnchanged, "snapshot demand analysis modified IR");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("snapshot_preserves_caller");
  ok &= expect(caller != nullptr, "snapshot preserves caller disappeared");
  if (caller == nullptr) {
    return false;
  }
  ok &= expect(countRegisterReadsOfGlobal(*caller, r10) == 0 &&
                   countRegisterReadsOfGlobal(*caller, rdi) == 0 &&
                   countRegisterReadsOfGlobal(*caller, rax) == 0,
               "snapshot metadata-only rerun left residual register reads");
  ok &= expect(caller->arg_size() == 1,
               "snapshot preserved RDI did not become a function parameter");
  const llvm::CallBase *rewrittenCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr &&
        call->getCalledOperand()->stripPointerCasts() == functionPointer) {
      rewrittenCall = call;
      break;
    }
  }
  ok &= expect(rewrittenCall != nullptr &&
                   rewrittenCall->getType() == i64,
               "snapshot rewritten indirect call missing i64 return");
  const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
  ok &= expect(sinkStore != nullptr, "snapshot preserves sink disappeared");
  if (sinkStore != nullptr) {
    const llvm::Value *value = sinkStore->getValueOperand();
    ok &= expect(rewrittenCall != nullptr &&
                     valueDependsOnValue(value, rewrittenCall),
                 "snapshot sink does not use indirect call return");
    ok &= expect(!caller->arg_empty() &&
                     valueDependsOnValue(value, caller->getArg(0)),
                 "snapshot sink does not use preserved RDI parameter");
    ok &= expect(valueContainsConstant(value, 0x1234),
                 "snapshot sink lost preserved R10 pre-call value");
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint") &&
                   !moduleHasInstructionMetadataNamed(
                       module,
                       "notdec.callsite_indirect_returns_hint"),
               "snapshot temporary call metadata survived finalize");
  return ok && verifyOk(
                   module,
                   "module failed verifier after snapshot preserves rerun");
}

// 正例 6：metadata 必须保存扣除显式 TypedReturn 后的有效保留槽。Phase 1
// 声明级 FunctionPreserves 同时写了 R10/RDI/RAX，但外部原型 TypedReturn=i64
// 使 RAX 是显式返回槽；metadata 只能保存有效位 R10/RDI，快照空
// CallsiteHints/FunctionPreserves 重跑时 RAX 仍必须按返回槽取值、R10/RDI 直通。
bool testPreservesMetadataStoresEffectiveMaskAfterTypedReturn() {
  llvm::LLVMContext context;
  llvm::Module module("demand-preserves-effective-metadata", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::FunctionType *extType =
      llvm::FunctionType::get(i64, {}, false);
  llvm::Function *ext = llvm::Function::Create(
      extType, llvm::GlobalValue::ExternalLinkage, "ext_typed_ret", module);
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "effective_metadata_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "effective_metadata_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 0x55), "R10");
    llvm::Value *ret = builder.CreateCall(ext, {}, "typed.ret");
    llvm::Value *r10After = loadRegister(builder, r10, "R10", "r10.after");
    llvm::Value *rdiAfter = loadRegister(builder, rdi, "RDI", "rdi.after");
    llvm::Value *sum = builder.CreateAdd(ret, r10After, "effective.sum");
    sum = builder.CreateAdd(sum, rdiAfter, "effective.sum.rdi");
    builder.CreateStore(sum, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.FixedArgs = 0;
  prototype.TypedReturn =
      notdec::bin2llvm::NativeExternalPrototype::ValueType::I64;
  std::map<std::string,
           std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>>
      functionPreserves;
  functionPreserves["ext_typed_ret"] = {
      {"R10", 64}, {"RDI", 64}, {"RAX", 64}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.FunctionPreserves = functionPreserves;
  localOptions.ExternalPrototypes["ext_typed_ret"] = prototype;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(
      moduleHasInstructionMetadataNamed(
          module, "notdec.callsite_preserves_hint"),
      "Phase 1 did not attach effective preserves metadata");
  ok &= expect(preservesMetadataMentionsRegister(module, "R10") &&
                   preservesMetadataMentionsRegister(module, "RDI") &&
                   !preservesMetadataMentionsRegister(module, "RAX"),
               "preserves metadata did not subtract explicit TypedReturn RAX");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  demandOptions.CallsiteHints.clear();
  demandOptions.FunctionPreserves.clear();
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  ok &= expect(demand.IrUnchanged,
               "effective-metadata snapshot demand analysis modified IR");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  rewriteOptions.CallsiteHints.clear();
  rewriteOptions.FunctionPreserves.clear();
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("effective_metadata_caller");
  ok &= expect(caller != nullptr,
               "effective-metadata snapshot caller disappeared");
  if (caller == nullptr) {
    return false;
  }
  ok &= expect(countRegisterReadsOfGlobal(*caller, r10) == 0 &&
                   countRegisterReadsOfGlobal(*caller, rdi) == 0 &&
                   countRegisterReadsOfGlobal(*caller, rax) == 0,
               "effective-metadata snapshot left residual register reads");
  ok &= expect(caller->arg_size() == 1,
               "effective-metadata RDI did not become parameter");
  const llvm::CallBase *rewrittenCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == ext) {
      rewrittenCall = call;
      break;
    }
  }
  ok &= expect(rewrittenCall != nullptr &&
                   rewrittenCall->getType() == i64,
               "effective-metadata external call missing i64 return");
  const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
  ok &= expect(sinkStore != nullptr,
               "effective-metadata sink store disappeared");
  if (sinkStore != nullptr) {
    const llvm::Value *value = sinkStore->getValueOperand();
    ok &= expect(rewrittenCall != nullptr &&
                     valueDependsOnValue(value, rewrittenCall),
                 "effective-metadata sink does not use TypedReturn result");
    ok &= expect(!caller->arg_empty() &&
                     valueDependsOnValue(value, caller->getArg(0)),
                 "effective-metadata sink does not use preserved RDI param");
    ok &= expect(valueContainsConstant(value, 0x55),
                 "effective-metadata sink lost preserved R10 value");
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint"),
               "effective-metadata temporary metadata survived finalize");
  return ok && verifyOk(
                   module,
                   "module failed verifier after effective preserves metadata");
}

// 正例 7：跳过 parser 直接构造 Returns 与 Preserves 运行时重叠，返回槽必须
// 优先：RAX 只能从调用返回值取得，绝不能同时保留 pre 值或既返回又直通；
// 同一声明里的 R10 仍正常直通。
bool testPreservesRuntimeOverlapReturnsTakePriority() {
  llvm::LLVMContext context;
  llvm::Module module("demand-preserves-runtime-overlap", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sinkRax = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "overlap_sink_rax");
  auto *sinkR10 = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "overlap_sink_r10");
  auto *pointerType = llvm::PointerType::get(context, 0);
  auto *functionPointer = new llvm::GlobalVariable(
      module, pointerType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "overlap_indirect_fp");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "overlap_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 0x1234), "R10");
    storeRegister(builder, rax, llvm::ConstantInt::get(i64, 0x5678), "RAX");
    builder.CreateCall(voidType, functionPointer, {});
    llvm::Value *raxAfter = loadRegister(builder, rax, "RAX", "rax.after");
    llvm::Value *r10After = loadRegister(builder, r10, "R10", "r10.after");
    builder.CreateStore(raxAfter, sinkRax);
    builder.CreateStore(r10After, sinkR10);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeCallsiteHint hint;
  hint.Caller = "overlap_caller";
  hint.Block = "entry";
  hint.Indirect = true;
  hint.Occurrence = 0;
  hint.Returns = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RAX", 64}};
  hint.Preserves = std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>{
      {"RAX", 64}, {"R10", 64}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(
      moduleHasInstructionMetadataNamed(
          module, "notdec.callsite_preserves_hint") &&
          preservesMetadataMentionsRegister(module, "R10") &&
          !preservesMetadataMentionsRegister(module, "RAX"),
      "runtime overlap metadata did not exclude return register RAX");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.CallsiteHints = {hint};
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                        demandOptions);
  ok &= expect(demand.IrUnchanged,
               "runtime overlap demand analysis modified IR");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.CallsiteHints = {hint};
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                      rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("overlap_caller");
  ok &= expect(caller != nullptr, "runtime overlap caller disappeared");
  if (caller == nullptr) {
    return false;
  }
  ok &= expect(countRegisterReadsOfGlobal(*caller, rax) == 0 &&
                   countRegisterReadsOfGlobal(*caller, r10) == 0,
               "runtime overlap left residual register reads");
  const llvm::CallBase *rewrittenCall = nullptr;
  for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr &&
        call->getCalledOperand()->stripPointerCasts() == functionPointer) {
      rewrittenCall = call;
      break;
    }
  }
  ok &= expect(rewrittenCall != nullptr &&
                   rewrittenCall->getType() == i64,
               "runtime overlap indirect call missing i64 return");
  const llvm::StoreInst *raxStore = findStoreToGlobal(*caller, sinkRax);
  ok &= expect(raxStore != nullptr, "runtime overlap rax sink disappeared");
  if (raxStore != nullptr) {
    const llvm::Value *value = raxStore->getValueOperand();
    ok &= expect(rewrittenCall != nullptr &&
                     valueDependsOnValue(value, rewrittenCall),
                 "runtime overlap RAX did not take the return slot");
    ok &= expect(!valueContainsConstant(value, 0x5678),
                 "runtime overlap RAX kept the pre-call preserved value");
  }
  const llvm::StoreInst *r10Store = findStoreToGlobal(*caller, sinkR10);
  ok &= expect(r10Store != nullptr, "runtime overlap r10 sink disappeared");
  if (r10Store != nullptr) {
    const llvm::Value *value = r10Store->getValueOperand();
    ok &= expect(valueContainsConstant(value, 0x1234),
                 "runtime overlap R10 lost preserved pre-call value");
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint"),
               "runtime overlap temporary metadata survived finalize");
  return ok && verifyOk(
                   module,
                   "module failed verifier after runtime overlap preserves");
}

// 正例 8：AArch64 LongDouble 返回槽（q0/z0[0:128)）必须从声明级
// preserves ["z0"] 中扣除，低 128 位绝不能被当作 preserved 直通。
bool testAArch64LongDoubleReturnSlotSubtractsPreserves() {
  llvm::LLVMContext context;
  llvm::Module module("demand-aarch64-long-double-preserves", context);
  module.setDataLayout("e-p:64:64");
  attachAArch64SubRegDemandAbi(module, "__aarch64_long_double_preserves_test");
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i128 = llvm::IntegerType::get(context, 128);
  auto *zType = llvm::IntegerType::get(context, 256);
  llvm::GlobalVariable *z0 =
      createRegisterGlobal(module, "z0", zType, 0x5000, 32);
  llvm::GlobalVariable *x0 = createRegisterGlobal(module, "x0");
  llvm::GlobalVariable *x1 = createRegisterGlobal(module, "x1");
  auto *sink = new llvm::GlobalVariable(
      module, i128, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "aarch64_long_double_preserves_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *strtold = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "strtold", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "aarch64_long_double_preserves_caller", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, x0, llvm::ConstantInt::get(i64, 0x1000), "x0");
  storeRegister(builder, x1, llvm::ConstantInt::get(i64, 0x2000), "x1");
  builder.CreateCall(strtold);
  llvm::Value *z0Value = loadRegister(builder, z0, "z0", "z0.returned", 32);
  llvm::Value *low128 = builder.CreateTrunc(z0Value, i128, "z0.low128");
  builder.CreateStore(low128, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.FixedArgs = 2;
  prototype.TypedReturn =
      notdec::bin2llvm::NativeExternalPrototype::ValueType::LongDouble;
  std::map<std::string, std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>>
      functionPreserves;
  functionPreserves["strtold"] = {{"z0", 0}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.FunctionPreserves = functionPreserves;
  localOptions.ExternalPrototypes["strtold"] = prototype;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(
      !preservesMetadataOverlapsBitRange(module, "z0", 0, 128),
      "AArch64 long double return slot z0[0:128) was kept as preserved");
  ok &= expect(preservesMetadataOverlapsBitRange(module, "z0", 128, 128),
               "AArch64 long double preserves lost upper z0 bits");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.FunctionPreserves = functionPreserves;
  demandOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOptions);
  ok &= expect(demand.IrUnchanged,
               "AArch64 long double preserves demand modified IR");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.FunctionPreserves = functionPreserves;
  rewriteOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  caller = module.getFunction("aarch64_long_double_preserves_caller");
  strtold = module.getFunction("strtold");
  z0 = module.getGlobalVariable("z0");
  sink = module.getGlobalVariable("aarch64_long_double_preserves_sink");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "AArch64 long double preserves left boundary nodes");
  ok &= expect(caller != nullptr && strtold != nullptr && sink != nullptr,
               "AArch64 long double preserves module pieces disappeared");
  if (caller != nullptr) {
    ok &= expect(z0 == nullptr || countRegisterReadsOfGlobal(*caller, z0) == 0,
                 "AArch64 long double preserves kept residual z0 read");
    llvm::CallBase *strtoldCall = nullptr;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledFunction() == strtold) {
        strtoldCall = const_cast<llvm::CallBase *>(call);
        break;
      }
    }
    ok &= expect(strtoldCall != nullptr &&
                     strtoldCall->getType()->isIntegerTy(128),
                 "AArch64 long double call lost i128 return");
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
    ok &= expect(sinkStore != nullptr && strtoldCall != nullptr &&
                     valueDependsOnValue(sinkStore->getValueOperand(),
                                         strtoldCall),
                 "AArch64 long double return did not feed sink");
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint"),
               "AArch64 long double preserves metadata survived finalize");
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 long double preserves");
}

// 正例 9：零参 void 外部声明（空 shape）上的声明级 preserves 在 Phase 3 也
// 必须直通调用前值，不得因为声明没有签名槽而被改写成 clobber_read。
bool testZeroArgVoidDeclarationPreservesThroughPhases() {
  llvm::LLVMContext context;
  llvm::Module module("demand-zero-arg-declaration-preserves", context);
  attachTestAbi(module);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r10 = createRegisterGlobal(module, "R10");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "zero_arg_preserves_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *asmNop = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "asm_nop", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "zero_arg_preserves_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, r10, llvm::ConstantInt::get(i64, 0x1234), "R10");
    builder.CreateCall(asmNop);
    llvm::Value *after = loadRegister(builder, r10, "R10", "r10.after");
    builder.CreateStore(after, sink);
    builder.CreateRetVoid();
  }

  std::map<std::string, std::vector<notdec::bin2llvm::NativeRegisterSlotSpec>>
      functionPreserves;
  functionPreserves["asm_nop"] = {{"R10", 0}};
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.FunctionPreserves = functionPreserves;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);
  bool ok = expect(preservesMetadataMentionsRegister(module, "R10"),
                   "Phase 1 did not attach zero-arg preserves metadata");

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  demandOptions.FunctionPreserves = functionPreserves;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOptions);
  ok &= expect(demand.IrUnchanged,
               "zero-arg preserves demand analysis modified IR");
  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.FunctionPreserves = functionPreserves;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  if (::getenv("NOTDEC_DEBUG_DEMAND_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  asmNop = module.getFunction("asm_nop");
  caller = module.getFunction("zero_arg_preserves_caller");
  r10 = module.getGlobalVariable("R10");
  sink = module.getGlobalVariable("zero_arg_preserves_sink");
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "zero-arg preserves left boundary nodes");
  ok &= expect(caller != nullptr && asmNop != nullptr && sink != nullptr,
               "zero-arg preserves module pieces disappeared");
  if (asmNop != nullptr) {
    ok &= expect(asmNop->isDeclaration() && asmNop->arg_empty() &&
                     asmNop->getReturnType()->isVoidTy(),
                 "zero-arg declaration signature changed");
  }
  if (caller != nullptr) {
    ok &= expect(r10 == nullptr ||
                     countRegisterReadsOfGlobal(*caller, r10) == 0,
                 "zero-arg declaration preserves kept residual R10 read");
    const llvm::StoreInst *sinkStore = findStoreToGlobal(*caller, sink);
    ok &= expect(sinkStore != nullptr &&
                     valueContainsConstant(sinkStore->getValueOperand(),
                                           0x1234),
                 "zero-arg declaration preserves lost pre-call R10 value");
    bool sawCall = false;
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledFunction() == asmNop) {
        sawCall = true;
      }
    }
    ok &= expect(sawCall, "zero-arg declaration call disappeared");
  }
  ok &= expect(!moduleHasInstructionMetadataNamed(
                   module, "notdec.callsite_preserves_hint"),
               "zero-arg declaration preserves metadata survived finalize");
  return ok &&
         verifyOk(module,
                  "module failed verifier after zero-arg preserves test");
}

} // namespace

int main() {
  bool ok = true;
  ok &= testCrossFunctionDemand();
  ok &= testReturnEntryDoesNotFabricateParamWithoutEntryUseOrCallIn();
  ok &= testReturnEntryExtendsParamWhenCallInChannelExists();
  ok &= testAddSubMulPropagatesCarryDemandedBits();
  ok &= testDeadEntryReadIsNotDemanded();
  ok &= testExternalCallBoundaryRead();
  ok &= testNonEscapingFrameUseClosure();
  ok &= testPtrToIntDerivedFrameEscape();
  ok &= testIndirectCallTargetOperandDemandsEntryParam();
  ok &= testMulByConstantTrailingZerosNarrowsDemand();
  ok &= testRootFunctionWithUnwrittenReturnPathSkipsAbiReturnLive();
  ok &= testRootFunctionEndingInKnownVoidDeleteCallSkipsAbiReturnLive();
  ok &= testRootFunctionTailCallingVoidInternalHelperSkipsAbiReturnLive();
  ok &= testFrameICmpDoesNotCauseFrameEscape();
  ok &= testEscapedFrameSkipsProvenCalleeSavedPrologueStore();
  ok &= testEscapedR14LowByteDeadPrologueStoreSkipped();
  ok &= testEscapedR14LowBytePrologueStoreKeptWhenLoaded();
  ok &= testEscapedFrameSkipsSplitCalleeSavedPrologueStore();
  ok &= testEscapedFrameSplitCalleeSavedPrologueStoreKeptWhenHighDefined();
  ok &=
      testEscapedFrameSplitCalleeSavedPrologueStoreKeptWhenMixedRegisters();
  ok &= testEscapedFrameSplitCalleeSavedPrologueStoreKeptWhenRawUseAndLoaded();
  ok &= testEscapedR15EpilogueRestoreLoadFeedsOnlyExitSkipped();
  ok &= testEscapedR15EpilogueRestoreLoadWithSemanticUseKept();
  ok &= testEscapedR15LowByteRawUseNotSkippedInSoundMode();
  ok &= testEscapedR15PinnedReturnKeepsEpilogueSaveObserved();
  ok &= testEscapedR15PhiMergedFrameLoadBlocksPrologueSkip();
  ok &= testEscapedR15SelectMergedFrameLoadBlocksPrologueSkip();
  ok &= testEscapedR15DynamicIntToPtrFrameLoadBlocksPrologueSkip();
  ok &= testEscapedR15DeadRestoreLoadExempted();
  ok &= testEscapedR15VolatileRestoreLoadBlocksPrologueSkip();
  ok &= testEscapedR15IcmpRestoreLoadUseBlocksPrologueSkip();
  ok &= testEscapedR15ExitlessCycleRestoreLoadBlocksPrologueSkip();
  ok &= testEscapedHighOffsetLeafLowByteRawUseKeptWhenLoaded();
  ok &= testUnaffectedEntryDemandBlockedAtExternalCaller();
  ok &= testUnaffectedEntryDemandBlockedAtCallbackRoot();
  ok &= testNonDominatingFrameStoreReachesLoadAndObservesIndirectReturn();
  ok &= testRootFunctionWithAnyKnownVoidClobberExitPathSkipsAbiReturnLive();
  ok &= testRootBoolReturnWithUnwrittenUpperRaxBitsNarrowsToI8();
  ok &= testRootBoolReturnWithPreservedCalleeSavedUpperBitsNarrowsToI8();
  ok &= testLoopCarriedFrameStoreAfterLoadReachesNextIteration();
  ok &= testRootNormalReturnIgnoresNonReturnRegisterExit();
  ok &= testRootKnownVoidClobberPathRespectsPreservingHelper();
  ok &= testPinnedSignatureInjectsExactLiveOutAndEntryDemand();
  ok &= testPartialPinnedSignaturesPreserveInferredSide();
  ok &= testPinnedVoidCalleeBlocksCallerLiveOutLeak();
  ok &= testSoundPinnedReturnsSkipCarrierFirst();
  ok &= testPinnedReturnsSoftObservationDoesNotLaunderHard();
  ok &= testLoopPhiThroughOrExitDoesNotRecurseForever();
  ok &= testMidGapEntryDemandDoesNotPropagateToCaller();
  ok &= testSparseHighBitAbiInputDemandPropagatesToCaller();
  ok &= testSparseHighBitInternalNonAbiInputDemandAndParamAlign();
  ok &= testMidRegisterNonAbiInputR12DoesNotPropagate();
  ok &= testMultiHopCalleeSavedResaveIsProven();
  ok &= testTransitiveKnownVoidInternalHelperSkipsAbiReturnLive();
  ok &= testRootBoolReturnWithNonPrimaryCallOutUpperBitsNarrowsToI8();
  ok &= testSelfEntryBoolReturnAndShapeNarrowsToI8();
  ok &= testSelfEntryBoolReturnOrShapeNarrowsToI8();
  ok &= testSelfEntryBoolReturnWithEntryLowByteKeepsFullLiveOut();
  ok &= testExternalVarArgSameRegisterEntryTailDoesNotDemandEntry();
  ok &= testExternalVarArgMarkedEntryTailDemandsEntry();
  ok &= testCrossFunctionExternalVarArgEntryCopyDemandsCallerParam();
  ok &= testInternalVarArgSkipsCallOutTailWhenCallerDoesNotUseReg();
  ok &= testInternalVarArgCrossRegisterCallOutMoveIsObserved();
  ok &= testX87St0CallOutObservedByStore();
  ok &= testX87St0CallOutUnobservedByPush();
  ok &= testVoidRootWithUpperOnlyRawUseSkipsAbiReturnLive();
  ok &= testRootWithLowByteRawUseAndEntryPathKeepsAbiReturnLive();
  ok &= testRootBoolReturnWithAbiInputUpperEntryOrShapeNarrowsToI8();
  ok &= testRootBoolReturnViaCalleeScratchUpperEntryNarrowsToI8();
  ok &= testRootWithOverwrittenAbiInputUpperBitsKeepsFullLiveOut();
  ok &= testRootShiftingCalleeUpperEntryIntoLowByteKeepsFullLiveOut();
  ok &= testRootBoolReturnWithVoidInternalCalleeUpperClobberNarrowsToI8();
  ok &= testRootReturnWithNonVoidCalleeUpperBitsKeepsFullLiveOut();
  ok &= testNonAbiRsiClobberAndEntryExitDoesNotCreateFakeReturn();
  ok &= testNonAbiRsiLocallyDefinedExitKeepsReturnSlot();
  ok &= testNonAbiRsiFakeReturnNotInterceptedInSoundMode();
  ok &= testExternalCalleeNonAbiReturnBecomesBoundaryRead();
  ok &= testInternalCalleeNonAbiReturnStillAllowed();
  ok &= testPinnedExternalNonAbiReturnStillHonored();
  ok &= testExternalAbiOutputReturnStillPropagates();
  ok &= testEntryStackNegativeSlotSkipsProvenR12Save();
  ok &= testEntryStackNegativeSlotEscapeKeepsR12Save();
  ok &= testEntryStackNonNegativeSlotKeepsR12Save();
  ok &= testEntryStackDefinedR12SaveIsKept();
  ok &= testPhiGuardStoreOnlyObservesDefinedIncoming();
  ok &= testPhiGuardNonConstantConditionKeepsEntryRsi();
  ok &= testPhiGuardIcmpSyncLoopPrunesEntryRsi();
  ok &= testPhiGuardBitAssemblyPrPrunesEntryRsi();
  ok &= testPhiGuardNonSyncSelfLoopKeepsEntryRsi();
  ok &= testPhiGuardSwitchTwoCasesKeepsEntryRsi();
  ok &= testPhiGuardOppositeDirectionKeepsEntryRsi();
  ok &= testPhiGuardAddOffsetIcmpPrunesEntryR9();
  ok &= testPhiGuardAllPredsPrunesEntryR9();
  ok &= testPhiGuardPartialPredsKeepsEntryR9();
  ok &= testPhiGuardTruncLowSlicePrunesEntryR9();
  ok &= testPhiGuardTruncLowSliceNonContradictionKeepsEntryR9();
  ok &= testNonEscapingFrameLoadProjectsPartialDemandBits();
  ok &= testEscapedFrameSafeLowLocalSpillProjectsPartialDemandBits();
  ok &= testEscapedFrameAtOrAboveEscapeBoundKeepsFullDemand();
  ok &= testEscapedFrameSafeLowWithoutLoadKeepsOutgoingStackArgDemand();
  ok &= testEscapedFrameSafeLowBeforeSameBlockVarArgCallKeepsDemand();
  ok &= testEscapedFrameSafeLowBeforeInternalVarArgCallKeepsDemand();
  ok &= testInternalVarArgOverflowStackStoreDemandsProducer();
  ok &= testEscapedFrameDynamicOffsetEscapeDisablesSafeLowBound();
  ok &= testEscapedFrameArithmeticDerivedEscapeDegradesOrigin();
  ok &= testPtrToIntMutuallyExclusiveBranchDoesNotEscapeR14Save();
  ok &= testPtrToIntEscapeReachableAfterR14SaveKeepsEntryObserved();
  ok &= testPtrToIntEscapeReachingR14SaveKeepsEntryObserved();
  ok &= testFshlIntrinsicDemandsEntryOperands();
  ok &= testCtlzIntrinsicDemandsEntryOperand();
  ok &= testNativeFrameKeepDoesNotDemandEntryValue();
  ok &= testOutgoingNarrowStackStoreDemandsEntry();
  ok &= testOutgoingNarrowStackStoreCoveredAfterDoesNotDemandEntry();
  ok &= testTailCallDynamicSpStackStoreDemandsEntry();
  ok &= testAArch64D8SubRegDemandMasks();
  ok &= testAArch64D8BitAssembledSaveDemandMasks();
  ok &= testWin64Xmm6SubRegDemandMasks();
  ok &= testCyclicCalleeSavedSaveClosureDemand();
  ok &= testAArch64D8LoopLshrRejectsPreservedDemand();
  ok &= testAArch64D8ZeroAndRejectsPreservedDemand();
  ok &= testWin64ShadowEntrySlotMapsToShadowAlloca();
  ok &= testDeepDiamondCalleeSavedSaveDemand();
  ok &= testUnfoundedPureCycleCalleeSavedSaveDemand();
  ok &= testAArch64IndirectCallReturnSlots();
  ok &= testAArch64LongDoubleExternalReturnSlot();
  ok &= testFloatingPointControlRegisterWriteDemandsEntry();
  ok &= testTier2NonAbiPartialPathMayBeEntryBlockedFromLiveOut();
  ok &= testTier2NonAbiChainDoesNotPropagateThroughMiddleCallee();
  ok &= testTier2NonAbiSoftIndirectCallInDoesNotCreateReturnSlot();
  ok &= testSoftEntryDemandDoesNotLaunderToHardThroughAbiInput();
  ok &= testFloatOutputPureExternalClobberAndEntryDoesNotCreateFloatReturn();
  ok &= testFloatOutputRealZeroConstantOrFloatDefKeepsFloatReturn();
  ok &= testSecondaryIntRdxClobberEntryHardObservationIntercepted();
  ok &= testSecondaryIntRdxClobberEntryNotInterceptedInSoundMode();
  ok &= testSecondaryIntRdxLocalDefinitionHardObservationPropagates();
  ok &= testSecondaryIntRdxSoftOnlyMixedPathBlocked();
  ok &= testConditionalNonAbiEntryR10ContainedInClassicPhiShape();
  ok &= testConditionalNonAbiEntryR10ContainedInSelectShape();
  ok &= testUnconditionalNonAbiEntryR10KeepsParam();
  ok &= testAllBranchNonAbiEntryR10KeepsParam();
  ok &= testConditionalEntryContainmentSkipsAbiInputAndSoundMode();
  ok &= testLongPhiRingConvergesToEntryDemand();
  ok &= testRootExternalFloatReturnCosSuppressesAbiReturnLive();
  ok &= testRootExternalFloatReturnPowEarlyReturnPathSuppressesAbiReturnLive();
  ok &= testRootExternalExplicitReturnSlotsSuppressesAbiReturnLive();
  ok &= testRootExternalIntegerReturnStrlenKeepsAbiReturnLive();
  ok &= testRootExternalUnknownCalleeKeepsAbiReturnLive();
  ok &= testRootExternalUnresolvedReturnSlotKeepsAbiReturnLive();
  ok &= testRootExternalExplicitReturnSlotTakesPrecedenceOverVoidMaxReturns();
  ok &= testRootX86FloatAbiReturnDoublePowerFmulAndConstants();
  ok &= testRootX86FloatAbiReturnFloat32Bit();
  ok &= testRootX86FloatAbiReturnAllowsFcmpSelfCompare();
  ok &= testRootAArch64FloatAbiReturnZ0DoubleAndFloat();
  ok &= testRootFloatAbiReturnDoesNotOverrideIntegerReturn();
  ok &= testRootFloatAbiReturnRejectsUnknownExternalVoidRoot();
  ok &= testRootFloatAbiReturnRejectsMixedPathNonFloatClobber();
  ok &= testRootFloatAbiReturnRejectsConsumedSqrtStoredToRam();
  ok &= testRootFloatAbiReturnRejectsCosStoredToRam();
  ok &= testRootFloatAbiReturnRejects128BitVectorZero();
  ok &= testRootFloatAbiReturnSkipsSt0();
  ok &= testRootFloatAbiReturnSkipsSoundMode();
  ok &= testRootFloatAbiReturnRejectsDirtyHigh32On64BitExit();
  ok &= testRootFloatAbiReturnRejects32BitTruncOfDouble();
  ok &= testRootFloatAbiReturnRejectsSplitDoubleSegmentedExit();
  ok &= testRootFloatAbiReturnRejectsPhiConsumedFmulDouble();
  ok &= testRootFloatAbiReturnEntryHighFullyUnwrittenLandsFloat();
  ok &= testRootFloatAbiReturnRejectsSelectConsumedFmulDouble();
  ok &= testRootFloatAbiReturnRejectsFPExtConsumedFmulFloat();
  ok &= testRootFloatAbiReturnRejectsCallInConsumedFmulDouble();
  ok &= testRootFloatAbiReturnExplicitReturnSlotWidthOverTypedFloat();
  ok &= testIndirectCallPreservesHintEndToEnd();
  ok &= testFunctionPreservesDeclaredCalleeThroughWrapper();
  ok &= testIndirectCallPreservesPartialWidth();
  ok &= testDefinedInternalCalleePreservesHintIgnored();
  ok &= testCallsitePreservesMetadataOnlySnapshotRerun();
  ok &= testPreservesMetadataStoresEffectiveMaskAfterTypedReturn();
  ok &= testPreservesRuntimeOverlapReturnsTakePriority();
  ok &= testAArch64LongDoubleReturnSlotSubtractsPreserves();
  ok &= testZeroArgVoidDeclarationPreservesThroughPhases();
  return ok ? 0 : 1;
}
