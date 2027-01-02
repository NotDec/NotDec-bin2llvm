#include "RegisterTestHarness.h"
#include "../lib/passes/register/RegisterCallsiteEvidence.h"
#include "../lib/passes/register/RegisterModel.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/Support/ModRef.h"
#include "llvm/ADT/DenseSet.h"

#include <chrono>
#include <map>
#include <string>

namespace notdec::bin2llvm {
uint64_t canonicalizeRegisterPointerPhiLoads(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);
uint64_t canonicalizeVectorRegisterAccesses(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

// 本测试目标没有暴露 lib/ 私有 include 路径；这里镜像
// RegisterEliminationInternal.h 里局部 SSA 效应摘要的公开数据结构与入口，
// 布局与生产代码保持完全一致。
struct SummaryRegisterFact {
  bool MayUseEntry = false;
  bool MayBeEntry = true;
  bool MayBeDefined = false;
  bool LiveOut = false;
  llvm::APInt MayUseEntryMask;
  llvm::APInt RawMayUseEntryMask;
  llvm::APInt MayBeEntryMask;
  llvm::APInt MayBeDefinedMask;
  llvm::APInt LiveInMask;
  llvm::APInt LiveOutMask;
  llvm::APInt ReturnEntryMask;
  bool HasExitOriginFacts = false;
  bool ExitOnlyNonAbiClobberOrEntry = false;
  bool ExitOnlyNonFloatClobberOrEntry = false;
  bool ExitOnlySecondaryIntClobberOrEntry = false;
};

struct FunctionSummaryFacts {
  bool NoReturn = false;
  std::map<std::string, SummaryRegisterFact> Registers;
};

struct AbiFacts {
  std::set<std::string> Inputs;
  std::vector<std::string> InputsInOrder;
  struct RegisterSlot {
    std::string UnitName;
    std::string AbiName;
    std::string MetaType;
    unsigned OffsetBits = 0;
    unsigned SizeBits = 0;
  };
  struct StackSlot {
    std::string Space;
    std::string MetaType;
    uint64_t Offset = 0;
    uint32_t MinSize = 0;
    uint32_t MaxSize = 0;
    uint32_t Align = 0;
    size_t AbiIndex = 0;
  };
  std::vector<RegisterSlot> IntegerInputsInOrder;
  std::vector<RegisterSlot> FloatInputsInOrder;
  std::vector<StackSlot> StackInputsInOrder;
  std::set<std::string> Outputs;
  std::vector<std::string> OutputsInOrder;
  std::vector<RegisterSlot> IntegerOutputsInOrder;
  std::vector<RegisterSlot> FloatOutputsInOrder;
  std::set<std::string> InternalParamRegisters;
  std::set<std::string> InternalReturnRegisters;
  std::set<std::string> Unaffected;
  std::map<std::string, llvm::APInt> UnaffectedMasks;
  std::set<std::string> KilledByCall;
  std::string StackPointer;
  uint64_t StackShift = 0;
};

struct LocalSsaEffectSummaryOptions {
  std::set<std::string> IgnoredRegisters;
  const NativeExternalPrototypeMap *Prototypes = nullptr;
  const std::set<llvm::Function *> *TargetFunctions = nullptr;
  bool IgnoreInternalVarArgCallIns = false;
  bool AbiInputsOnly = false;
  std::vector<NativeCallsiteHint> CallsiteHints;
  std::map<std::string, std::vector<NativeRegisterSlotSpec>>
      FunctionPreserves;
  std::map<std::string, NativeSignaturePin> PinnedSignatures;
};

enum class NativeSignatureSlotKind {
  IntegerRegister,
  FloatRegister,
  IntegerStack,
  FloatStack,
};

struct NativeSignatureSlot {
  NativeSignatureSlotKind Kind = NativeSignatureSlotKind::IntegerRegister;
  const RegisterUnit *Unit = nullptr;
  std::string AbiName;
  std::string MetaType;
  std::string StackSpace;
  uint64_t StackOffset = 0;
  uint32_t StackSize = 0;
  uint32_t StackAlign = 0;
  unsigned OffsetBits = 0;
  unsigned SizeBits = 0;
  llvm::Type *LlvmType = nullptr;
  bool PreserveParam = false;
};

struct SignatureShape {
  std::vector<NativeSignatureSlot> Params;
  std::vector<NativeSignatureSlot> Returns;
  bool VarArg = false;
  unsigned MaxArgs = 0;
};

AbiFacts
collectAbiFacts(const llvm::Module &module,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units);
std::map<llvm::Function *, FunctionSummaryFacts>
computeLocalSsaEffectSummary(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const LocalSsaEffectSummaryOptions &options);
void attachLocalSsaEffectSummaryMetadata(
    llvm::Module &module,
    const std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::set<std::string> &ignoredRegisters);

std::map<llvm::Function *, SignatureShape>
buildDemandSignatureShapes(
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions = false);

std::map<llvm::Function *, FunctionSummaryFacts>
computeQuickRegisterPreScan(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::set<std::string> &ignoredRegisters,
    const NativeExternalCallShapeMap &externalShapes);

struct LocalSsaCallsiteEvidenceOptions {
  std::set<std::string> IgnoredRegisters;
  const NativeExternalCallShapeMap *ExternalShapes = nullptr;
  const std::vector<NativeRegisterCallInputSlot> *EvidenceSlots = nullptr;
  const llvm::DenseSet<const llvm::Value *> *FloatWrittenValues = nullptr;
  bool Sound = false;
};

std::vector<NativeRegisterExternalCallsite>
collectLocalSsaExternalCallsiteEvidence(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const LocalSsaCallsiteEvidenceOptions &options);

uint64_t pruneUnselectedLocalCallIns(
    llvm::Module &module,
    const std::map<const llvm::CallBase *,
                   std::vector<NativeRegisterCallInputSlot>> &selectedSlots,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

NativeExternalCallsiteShapeMap inferExternalCallShapes(
    NativeExternalPrototypeMap &prototypes,
    const std::vector<NativeRegisterExternalCallsite> &externalCallsites,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    bool annotateVarArgTailInputs = false);

void inferIndirectCallInputs(
    const std::vector<NativeRegisterExternalCallsite> &externalCallsites,
    std::map<const llvm::CallBase *,
             std::vector<NativeRegisterCallInputSlot>> &out);

const llvm::Value *peelLosslessBitReassembly(const llvm::Value *value);

bool truncateKnownAndDerivedNoReturnCalls(
    llvm::Module &module, const NativeExternalPrototypeMap &prototypes,
    const std::map<llvm::Function *, FunctionSummaryFacts> *facts = nullptr,
    const std::set<llvm::Function *> *extraNoReturn = nullptr);

namespace demand_detail {
std::map<llvm::Function *, FunctionSummaryFacts>
readRegisterSummaryFacts(llvm::Module &module);
}

} // namespace notdec::bin2llvm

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

bool hasBoundaryForUnit(
    llvm::Function &function,
    notdec::bin2llvm::NativeRegisterBoundaryKind kind,
    llvm::GlobalVariable *global) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info && info->Kind == kind && info->Global == global) {
      return true;
    }
  }
  return false;
}

const llvm::CallInst *findCallToName(llvm::Function &function,
                                     llvm::StringRef name) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName() == name) {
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
        info->Global == rdx && info->BitOffset == 0 &&
        (info->BitWidth == 32 || info->BitWidth == 64)) {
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

// 内部链接纯外部 thunk 的直接调用点应转发到真实外部声明，死 thunk 删除；
// 调用者写入的 RDI 必须同时落到 !notdec.external_inputs 和 call_in 锚点。
bool testPureExternalThunkDirectCallsForwarded() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-pure-external-thunk", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "pure_thunk_ext", module);
  llvm::Function *thunk = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pure_external_thunk",
      module);
  llvm::BasicBlock *thunkEntry =
      llvm::BasicBlock::Create(context, "entry", thunk);
  llvm::IRBuilder<> thunkBuilder(thunkEntry);
  thunkBuilder.CreateCall(external);
  thunkBuilder.CreateRetVoid();

  llvm::Function *caller =
      llvm::Function::Create(voidType, llvm::GlobalValue::InternalLinkage,
                             "pure_thunk_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 42),
                "RDI");
  builder.CreateCall(thunk);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("pure_thunk_caller");
  bool ok = expect(caller != nullptr, "pure thunk caller is missing");
  ok &= expect(module.getFunction("pure_external_thunk") == nullptr,
               "dead pure external thunk was not erased");
  if (caller == nullptr) {
    return false;
  }
  bool sawForwardedCall = false;
  bool sawCallIn = false;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (call->getCalledFunction() == external) {
      sawForwardedCall = true;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info &&
        info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
        info->Global == rdi) {
      sawCallIn = true;
    }
  }
  ok &= expect(sawForwardedCall,
               "pure external thunk call was not forwarded to @pure_thunk_ext");
  ok &= expect(sawCallIn,
               "forwarded external call has no RDI call_in evidence");

  bool sawExternalRdiInput = false;
  if (llvm::NamedMDNode *named =
          module.getNamedMetadata("notdec.external_inputs")) {
    for (llvm::MDNode *node : named->operands()) {
      bool calleeMatches = false;
      bool inputsMatch = false;
      for (const llvm::MDOperand &operand : node->operands()) {
        auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
        if (text == nullptr) {
          continue;
        }
        llvm::StringRef value = text->getString();
        if (value == "callee=pure_thunk_ext") {
          calleeMatches = true;
        }
        if (value.starts_with("inputs=") && value.contains("RDI")) {
          inputsMatch = true;
        }
      }
      if (calleeMatches && inputsMatch) {
        sawExternalRdiInput = true;
      }
    }
  }
  ok &= expect(
      sawExternalRdiInput,
      "!notdec.external_inputs does not record RDI for @pure_thunk_ext");
  return ok && verifyOk(
                    module,
                    "module failed verifier after pure thunk forward test");
}

// 被 notdec.preserved.functions 或全局变量取地址引用的纯外部 thunk：直接
// 调用仍要转发，但 thunk 定义必须保留。
bool testPreservedOrAddressTakenExternalThunkKept() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-preserved-external-thunk", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "kept_thunk_ext", module);
  auto createThunk = [&](llvm::StringRef name) {
    llvm::Function *thunk = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", thunk);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(external);
    builder.CreateRetVoid();
    return thunk;
  };
  llvm::Function *preservedThunk = createThunk("kept_preserved_thunk");
  llvm::Function *addressedThunk = createThunk("kept_addressed_thunk");
  auto *ptrType = llvm::PointerType::get(context, 0);
  new llvm::GlobalVariable(module, ptrType, false,
                           llvm::GlobalValue::ExternalLinkage, addressedThunk,
                           "kept_thunk_address");
  auto createCaller = [&](llvm::StringRef name, llvm::Function *thunk) {
    llvm::Function *caller = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 7),
                  "RDI");
    builder.CreateCall(thunk);
    builder.CreateRetVoid();
    return caller;
  };
  createCaller("kept_preserved_caller", preservedThunk);
  createCaller("kept_addressed_caller", addressedThunk);
  module.getOrInsertNamedMetadata("notdec.preserved.functions")
      ->addOperand(llvm::MDNode::get(
          context, llvm::MDString::get(context, "kept_preserved_thunk")));

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  bool ok = true;
  ok &= expect(module.getFunction("kept_preserved_thunk") != nullptr,
               "preserved pure external thunk was erased");
  ok &= expect(module.getFunction("kept_addressed_thunk") != nullptr,
               "address-taken pure external thunk was erased");
  auto callerTargetsExternal = [&](llvm::StringRef callerName) {
    llvm::Function *caller = module.getFunction(callerName);
    if (caller == nullptr) {
      return false;
    }
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() == external) {
        return true;
      }
    }
    return false;
  };
  ok &= expect(callerTargetsExternal("kept_preserved_caller"),
               "preserved thunk caller was not forwarded to @kept_thunk_ext");
  ok &= expect(callerTargetsExternal("kept_addressed_caller"),
               "address-taken thunk caller was not forwarded to @kept_thunk_ext");
  return ok && verifyOk(
                    module,
                    "module failed verifier after preserved thunk forward test");
}

// 非纯 wrapper（调用前写寄存器、多基本块、转发到内部非 thunk 函数）不得
// 被转发，也不得删除。
bool testNonPureWrapperNotForwarded() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-non-pure-wrapper", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "non_pure_ext", module);

  llvm::Function *internalImpl = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "non_pure_internal_impl",
      module);
  llvm::BasicBlock *internalEntry =
      llvm::BasicBlock::Create(context, "entry", internalImpl);
  llvm::IRBuilder<> internalBuilder(internalEntry);
  storeRegister(internalBuilder, rdi,
                llvm::ConstantInt::get(rdi->getValueType(), 1), "RDI");
  internalBuilder.CreateCall(external);
  internalBuilder.CreateRetVoid();

  llvm::Function *wrapperStore = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "non_pure_wrapper_store",
      module);
  llvm::BasicBlock *storeEntry =
      llvm::BasicBlock::Create(context, "entry", wrapperStore);
  llvm::IRBuilder<> storeBuilder(storeEntry);
  storeRegister(storeBuilder, rdi,
                llvm::ConstantInt::get(rdi->getValueType(), 2), "RDI");
  storeBuilder.CreateCall(external);
  storeBuilder.CreateRetVoid();

  llvm::Function *wrapperMulti = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "non_pure_wrapper_multi",
      module);
  llvm::BasicBlock *multiEntry =
      llvm::BasicBlock::Create(context, "entry", wrapperMulti);
  llvm::BasicBlock *multiBody =
      llvm::BasicBlock::Create(context, "body", wrapperMulti);
  llvm::IRBuilder<> multiEntryBuilder(multiEntry);
  multiEntryBuilder.CreateBr(multiBody);
  llvm::IRBuilder<> multiBodyBuilder(multiBody);
  multiBodyBuilder.CreateCall(external);
  multiBodyBuilder.CreateRetVoid();

  llvm::Function *wrapperInternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "non_pure_wrapper_internal",
      module);
  llvm::BasicBlock *wrapperInternalEntry =
      llvm::BasicBlock::Create(context, "entry", wrapperInternal);
  llvm::IRBuilder<> wrapperInternalBuilder(wrapperInternalEntry);
  wrapperInternalBuilder.CreateCall(internalImpl);
  wrapperInternalBuilder.CreateRetVoid();

  auto createCaller = [&](llvm::StringRef name, llvm::Function *wrapper) {
    llvm::Function *caller = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(wrapper);
    builder.CreateRetVoid();
    return caller;
  };
  createCaller("non_pure_caller_store", wrapperStore);
  createCaller("non_pure_caller_multi", wrapperMulti);
  createCaller("non_pure_caller_internal", wrapperInternal);

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  bool ok = true;
  ok &= expect(module.getFunction("non_pure_wrapper_store") != nullptr,
               "register-writing wrapper was erased");
  ok &= expect(module.getFunction("non_pure_wrapper_multi") != nullptr,
               "multi-block wrapper was erased");
  ok &= expect(module.getFunction("non_pure_wrapper_internal") != nullptr,
               "internal-call wrapper was erased");
  auto callerTargets = [&](llvm::StringRef callerName,
                           llvm::StringRef calleeName) {
    llvm::Function *caller = module.getFunction(callerName);
    if (caller == nullptr) {
      return false;
    }
    for (llvm::Instruction &inst : llvm::instructions(*caller)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call != nullptr && call->getCalledFunction() != nullptr &&
          call->getCalledFunction()->getName() == calleeName) {
        return true;
      }
    }
    return false;
  };
  ok &= expect(callerTargets("non_pure_caller_store", "non_pure_wrapper_store"),
               "register-writing wrapper call was unexpectedly forwarded");
  ok &= expect(callerTargets("non_pure_caller_multi", "non_pure_wrapper_multi"),
               "multi-block wrapper call was unexpectedly forwarded");
  ok &= expect(
      callerTargets("non_pure_caller_internal", "non_pure_wrapper_internal"),
      "internal-call wrapper call was unexpectedly forwarded");
  return ok &&
         verifyOk(module, "module failed verifier after non-pure wrapper test");
}

// 纯外部 thunk 指向已知 noreturn 外部函数：调用转发后，调用者调用点之后
// 的代码必须截断成 unreachable。
bool testPureExternalThunkToNoReturnTruncatesCaller() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-pure-external-thunk-noreturn", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "pure_thunk_noreturn_ext",
      module);
  llvm::Function *thunk = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pure_noreturn_thunk",
      module);
  llvm::BasicBlock *thunkEntry =
      llvm::BasicBlock::Create(context, "entry", thunk);
  llvm::IRBuilder<> thunkBuilder(thunkEntry);
  thunkBuilder.CreateCall(external);
  thunkBuilder.CreateRetVoid();

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "pure_noreturn_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(thunk);
  storeRegister(builder, rdi, llvm::ConstantInt::get(rdi->getValueType(), 9),
                "RDI");
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.NoReturn = true;
  options.ExternalPrototypes.emplace("pure_thunk_noreturn_ext", prototype);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  caller = module.getFunction("pure_noreturn_caller");
  bool ok = expect(caller != nullptr, "noreturn thunk caller is missing");
  ok &= expect(module.getFunction("pure_noreturn_thunk") == nullptr,
               "noreturn pure external thunk was not erased");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallInst *forwardedCall = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call != nullptr && call->getCalledFunction() == external) {
      forwardedCall = call;
    }
  }
  ok &= expect(
      forwardedCall != nullptr,
      "noreturn thunk call was not forwarded to @pure_thunk_noreturn_ext");
  ok &= expect(
      !caller->empty() &&
          llvm::isa<llvm::UnreachableInst>(caller->back().back()),
      "forwarded noreturn call did not truncate the caller to unreachable");
  if (forwardedCall != nullptr) {
    ok &= expect(
        forwardedCall->getNextNode() != nullptr &&
            llvm::isa<llvm::UnreachableInst>(forwardedCall->getNextNode()),
        "caller code after the forwarded noreturn call was not removed");
  }
  return ok && verifyOk(
                    module,
                    "module failed verifier after noreturn thunk forward test");
}

// 条件 noreturn：glibc/gnulib @error / @error_at_line 在 status 非零时必然
// 不返回；调用点后必须截断成 unreachable，不可达后继块被删除。
bool testConditionalNoReturnErrorNonZeroTruncates() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-nonzero", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_nonzero_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *error = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "error_nonzero_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *after = llvm::BasicBlock::Create(context, "after", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(rdi->getValueType(), 1), "RDI");
  builder.CreateCall(error);
  builder.CreateBr(after);
  builder.SetInsertPoint(after);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_nonzero_caller");
  bool ok = expect(caller != nullptr, "error nonzero caller is missing");
  if (caller == nullptr) {
    return false;
  }
  ok &= expect(caller->size() == 1,
               "unreachable block after error(status != 0) survived");
  const llvm::CallInst *call = findCallToName(*caller, "error");
  ok &= expect(call != nullptr, "error call disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error(status != 0) call was not truncated to unreachable");
  ok &= expect(blockEndsWithUnreachable(*caller, "entry"),
               "error(status != 0) entry block does not end in unreachable");
  return ok &&
         verifyOk(module, "module failed verifier after error nonzero test");
}

// EDI 由 notdec.partial_write.i64.i32(..., 2, offset 0) 写成非零常量：同样
// 属于可证明的 status != 0，@error_at_line 之后要截断。
bool testConditionalNoReturnErrorAtLinePartialWriteTruncates() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-at-line-partial-write", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_at_line_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *errorAtLine = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error_at_line", module);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdi->getType(), i32Type, 64, 32);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "error_at_line_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *after = llvm::BasicBlock::Create(context, "after", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(partialWrite,
                     {rdi, llvm::ConstantInt::get(i32Type, 2),
                      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                                             0)});
  builder.CreateCall(errorAtLine);
  builder.CreateBr(after);
  builder.SetInsertPoint(after);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_at_line_caller");
  bool ok = expect(caller != nullptr, "error_at_line caller is missing");
  if (caller == nullptr) {
    return false;
  }
  ok &= expect(caller->size() == 1,
               "unreachable block after error_at_line(status != 0) survived");
  const llvm::CallInst *call = findCallToName(*caller, "error_at_line");
  ok &= expect(call != nullptr, "error_at_line call disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error_at_line(status != 0) call was not truncated to "
               "unreachable");
  ok &= expect(blockEndsWithUnreachable(*caller, "entry"),
               "error_at_line entry block does not end in unreachable");
  return ok && verifyOk(
                   module,
                   "module failed verifier after error_at_line partial write "
                   "test");
}

// status == 0：error 会正常返回，绝不能截断。
bool testConditionalNoReturnErrorZeroStatusKeepsCode() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-zero", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_zero_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *error = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "error_zero_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *after = llvm::BasicBlock::Create(context, "after", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(rdi->getValueType(), 0), "RDI");
  builder.CreateCall(error);
  builder.CreateBr(after);
  builder.SetInsertPoint(after);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_zero_caller");
  bool ok = expect(caller != nullptr, "error zero caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallInst *call = findCallToName(*caller, "error");
  ok &= expect(call != nullptr, "error(0) call disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   !llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error(status == 0) was incorrectly truncated");
  bool hasReturn = false;
  for (const llvm::BasicBlock &block : *caller) {
    hasReturn |= llvm::isa<llvm::ReturnInst>(block.getTerminator());
  }
  ok &= expect(hasReturn, "code after error(status == 0) was not preserved");
  return ok && verifyOk(module, "module failed verifier after error zero test");
}

// status 来自动态 load：不能证明非零，必须保留 fallthrough。
bool testConditionalNoReturnErrorDynamicStatusKeepsCode() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-dynamic", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *dynamicStatus = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_dynamic_status");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_dynamic_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *error = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "error_dynamic_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *after = llvm::BasicBlock::Create(context, "after", caller);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *status = builder.CreateLoad(
      llvm::Type::getInt64Ty(context), dynamicStatus, "status");
  storeRegister(builder, rdi, status, "RDI");
  builder.CreateCall(error);
  builder.CreateBr(after);
  builder.SetInsertPoint(after);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_dynamic_caller");
  bool ok = expect(caller != nullptr, "error dynamic caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallInst *call = findCallToName(*caller, "error");
  ok &= expect(call != nullptr, "dynamic-status error call disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   !llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error with dynamic status was incorrectly truncated");
  bool hasReturn = false;
  for (const llvm::BasicBlock &block : *caller) {
    hasReturn |= llvm::isa<llvm::ReturnInst>(block.getTerminator());
  }
  ok &= expect(hasReturn,
               "code after error with dynamic status was not preserved");
  return ok &&
         verifyOk(module, "module failed verifier after error dynamic test");
}

// status 写与 error 之间隔着普通调用：参数寄存器可能已被 clobber，不能截断。
bool testConditionalNoReturnErrorHelperCallBlocksTruncation() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-helper-call", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_helper_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "status_helper", module);
  llvm::Function *error = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "error_helper_caller",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *after = llvm::BasicBlock::Create(context, "after", caller);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi,
                llvm::ConstantInt::get(rdi->getValueType(), 1), "RDI");
  builder.CreateCall(helper);
  builder.CreateCall(error);
  builder.CreateBr(after);
  builder.SetInsertPoint(after);
  builder.CreateStore(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_helper_caller");
  bool ok = expect(caller != nullptr, "error helper caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallInst *call = findCallToName(*caller, "error");
  ok &= expect(call != nullptr, "error call after helper disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   !llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error after a clobbering helper call was incorrectly "
               "truncated");
  bool hasReturn = false;
  for (const llvm::BasicBlock &block : *caller) {
    hasReturn |= llvm::isa<llvm::ReturnInst>(block.getTerminator());
  }
  ok &= expect(hasReturn,
               "code after error following a helper call was not preserved");
  return ok && verifyOk(
                   module,
                   "module failed verifier after error helper call test");
}

// x87 ST0 是 SysV long double 返回槽：调用后读 @ST0 必须物化成
// notdec.reg.call_out，函数出口写 @ST0 必须物化成 notdec.reg.exit。ST1
// 只是窗口内部状态，仍不能生成 call_out/exit；x87 也绝不通过 call_in 传参。
bool testLocalX87St0CallOutAndExit() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-x87-st0-boundary", context);
  attachTestAbi(module);
  llvm::Type *i80 = llvm::Type::getIntNTy(context, 80);
  llvm::GlobalVariable *st0 =
      createRegisterGlobal(module, "ST0", i80, 0x1100, 10);
  llvm::GlobalVariable *st1 =
      createRegisterGlobal(module, "ST1", i80, 0x1110, 10);

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "x87_returning_external",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "x87_st0_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(external);
  llvm::Value *returned =
      loadRegister(builder, st0, "ST0", "x87.returned", 10);
  storeRegister(builder, st0, returned, "ST0", 10);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSASummary summary =
      notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_LOCALSSA_TEST") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *rewritten = module.getFunction("x87_st0_user");
  bool ok = expect(rewritten != nullptr, "x87 ST0 user function missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(summary.CallOutNodes >= 1,
               "local SSA did not create an ST0 call_out");
  ok &= expect(summary.ExitAnchors >= 1,
               "local SSA did not create an ST0 exit anchor");
  ok &= expect(hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, st0),
               "ST0 call_out boundary missing");
  ok &= expect(hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, st0),
               "ST0 exit anchor missing");
  ok &= expect(!hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, st0),
               "ST0 must not be passed through call_in");
  ok &= expect(!hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, st1),
               "ST1 must not be passed through call_in");
  ok &= expect(!hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, st1),
               "ST1 must not get a call_out boundary");
  ok &= expect(!hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, st1),
               "ST1 must not get an exit anchor");
  return ok &&
         verifyOk(module, "module failed verifier after x87 ST0 boundary test");
}

bool testConditionalNoReturnErrorAcrossCmovDiamondTruncates() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-cmov-diamond", context);
  attachTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_cmov_condition");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_cmov_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *error = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rsi->getType(), i32Type, 64, 32);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "error_cmov_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *cmovTrue =
      llvm::BasicBlock::Create(context, "cmov_true", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call_bb", caller);
  llvm::BasicBlock *afterError =
      llvm::BasicBlock::Create(context, "after_error", caller);

  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
  storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 0), "RSI");
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  builder.CreateCondBr(cond, cmovTrue, callBlock);

  builder.SetInsertPoint(cmovTrue);
  builder.CreateCall(
      partialWrite,
      {rsi, llvm::ConstantInt::get(i32Type, 75),
       llvm::ConstantInt::get(i64Type, 0)});
  builder.CreateBr(callBlock);

  builder.SetInsertPoint(callBlock);
  storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 0), "RAX");
  builder.CreateCall(error);
  builder.CreateBr(afterError);

  builder.SetInsertPoint(afterError);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_cmov_caller");
  bool ok = expect(caller != nullptr, "error cmov caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallInst *call = findCallToName(*caller, "error");
  ok &= expect(call != nullptr, "error call in cmov diamond disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error(status != 0) across cmov diamond was not truncated");
  bool hasSinkStore = false;
  for (const llvm::BasicBlock &block : *caller) {
    for (const llvm::Instruction &inst : block) {
      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        hasSinkStore |= store->getPointerOperand() == sink;
      }
    }
  }
  ok &= expect(!hasSinkStore,
               "code after error survived the cmov diamond truncation");
  return ok && verifyOk(
                   module,
                   "module failed verifier after error cmov diamond test");
}

// 两条前驱分别写 RDI=1 与 RDI=0：只要有一条路径可能为零，就不能把
// error(status, ...) 当 noreturn 截断。
bool testConditionalNoReturnErrorMixedPredecessorStatusKeepsCode() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-mixed-predecessors", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "error_mixed_condition");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "error_mixed_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *error = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "error_mixed_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *statusOne =
      llvm::BasicBlock::Create(context, "status_one", caller);
  llvm::BasicBlock *statusZero =
      llvm::BasicBlock::Create(context, "status_zero", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call_bb", caller);
  llvm::BasicBlock *afterError =
      llvm::BasicBlock::Create(context, "after_error", caller);

  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0), "RDI");
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  builder.CreateCondBr(cond, statusOne, statusZero);

  builder.SetInsertPoint(statusOne);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
  builder.CreateBr(callBlock);

  builder.SetInsertPoint(statusZero);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0), "RDI");
  builder.CreateBr(callBlock);

  builder.SetInsertPoint(callBlock);
  builder.CreateCall(error);
  builder.CreateBr(afterError);

  builder.SetInsertPoint(afterError);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_mixed_caller");
  bool ok = expect(caller != nullptr, "error mixed caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallInst *call = findCallToName(*caller, "error");
  ok &= expect(call != nullptr, "error call with mixed status disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   !llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error with a zero-status predecessor was incorrectly "
               "truncated");
  bool hasSinkStore = false;
  bool hasReturn = false;
  for (const llvm::BasicBlock &block : *caller) {
    hasReturn |= llvm::isa<llvm::ReturnInst>(block.getTerminator());
    for (const llvm::Instruction &inst : block) {
      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        hasSinkStore |= store->getPointerOperand() == sink;
      }
    }
  }
  ok &= expect(hasSinkStore,
               "code after error was deleted despite a zero-status "
               "predecessor");
  ok &= expect(hasReturn,
               "code after error with mixed predecessor status was lost");
  return ok && verifyOk(
                   module,
                   "module failed verifier after error mixed predecessors");
}

// 非零 status 在 entry 写好后，其中一条路径还经过普通 helper 调用：helper
// 可能 clobber RDI，这条路径不可证明，不能截断。
bool testConditionalNoReturnErrorHelperCallOnOneBranchKeepsCode() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-error-helper-branch", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "error_helper_branch_condition");
  auto *sink = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr,
      "error_helper_branch_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *helper = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "status_helper", module);
  llvm::Function *error = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "error", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "error_helper_branch_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *helperBlock =
      llvm::BasicBlock::Create(context, "helper_bb", caller);
  llvm::BasicBlock *directBlock =
      llvm::BasicBlock::Create(context, "direct_bb", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call_bb", caller);
  llvm::BasicBlock *afterError =
      llvm::BasicBlock::Create(context, "after_error", caller);

  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
  llvm::Value *cond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  builder.CreateCondBr(cond, helperBlock, directBlock);

  builder.SetInsertPoint(helperBlock);
  builder.CreateCall(helper);
  builder.CreateBr(callBlock);

  builder.SetInsertPoint(directBlock);
  builder.CreateBr(callBlock);

  builder.SetInsertPoint(callBlock);
  builder.CreateCall(error);
  builder.CreateBr(afterError);

  builder.SetInsertPoint(afterError);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 7), sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  caller = module.getFunction("error_helper_branch_caller");
  bool ok = expect(caller != nullptr, "error helper branch caller is missing");
  if (caller == nullptr) {
    return false;
  }
  const llvm::CallInst *call = findCallToName(*caller, "error");
  ok &= expect(call != nullptr, "error call after helper branch disappeared");
  ok &= expect(call != nullptr && call->getNextNode() != nullptr &&
                   !llvm::isa<llvm::UnreachableInst>(call->getNextNode()),
               "error with a helper-call predecessor was incorrectly "
               "truncated");
  bool hasSinkStore = false;
  bool hasReturn = false;
  for (const llvm::BasicBlock &block : *caller) {
    hasReturn |= llvm::isa<llvm::ReturnInst>(block.getTerminator());
    for (const llvm::Instruction &inst : block) {
      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        hasSinkStore |= store->getPointerOperand() == sink;
      }
    }
  }
  ok &= expect(hasSinkStore,
               "code after error was deleted despite the helper-call "
               "predecessor");
  ok &= expect(hasReturn,
               "code after error with a helper-call predecessor was lost");
  return ok && verifyOk(
                   module,
                   "module failed verifier after error helper branch test");
}

// 相关分支边线程化（threadCorrelatedEntryPhiEdges）正/负例共用骨架：
// bb_p1/bb_p2 均在无写前提下检查条件后进入 bb_pred，bb_pred 无条件进入
// bb_merge（合并 R14 入口值与 bb_def 写入的定义值），bb_merge -> bb_guard
// 再次以同一条件分支：为真去 bb_skip（不用 R14），为假去 bb_use
// （把 R14 存入 sink；bb_use 还有来自 bb_else 的定义值入边，保证 R14
// 在 bb_use 处以 PHI 形式被使用，与真实 quote_name_buf 的形态一致）。
// Load 模式的条件走栈槽 load，Ssa 模式直接用 R8 入口值；
// LoadStoreBlocked 在 bb_pred 插入可能写内存的 store；
// LoadInconsistentPred 让 bb_p2 在条件为假时进入 bb_pred（与 bb_p1 相反）；
// CrossBlockLoadWithStoreBlocked 让 bb_p1 复用更早支配块 bb_load 的 load，
// 且 bb_load 与 bb_p1 之间经 bb_mid_store 对未知指针（sink）store。
enum class CorrelatedEntryCaseKind {
  Load,
  Ssa,
  LoadStoreBlocked,
  LoadInconsistentPred,
  CrossBlockLoadWithStoreBlocked,
};

struct CorrelatedEntryCase {
  llvm::Function *Function = nullptr;
  llvm::GlobalVariable *R14 = nullptr;
  llvm::GlobalVariable *Sink = nullptr;
};

CorrelatedEntryCase buildCorrelatedEntryCase(
    llvm::Module &module, CorrelatedEntryCaseKind kind,
    const char *functionName) {
  llvm::LLVMContext &context = module.getContext();
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "correlated_cond");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "correlated_sink");

  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *p1 = llvm::BasicBlock::Create(context, "bb_p1", function);
  llvm::BasicBlock *p2 = llvm::BasicBlock::Create(context, "bb_p2", function);
  llvm::BasicBlock *pred =
      llvm::BasicBlock::Create(context, "bb_pred", function);
  llvm::BasicBlock *def =
      llvm::BasicBlock::Create(context, "bb_def", function);
  llvm::BasicBlock *elseBlock =
      llvm::BasicBlock::Create(context, "bb_else", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "bb_merge", function);
  llvm::BasicBlock *guard =
      llvm::BasicBlock::Create(context, "bb_guard", function);
  llvm::BasicBlock *use =
      llvm::BasicBlock::Create(context, "bb_use", function);
  llvm::BasicBlock *skip =
      llvm::BasicBlock::Create(context, "bb_skip", function);
  llvm::BasicBlock *done =
      llvm::BasicBlock::Create(context, "bb_done", function);

  llvm::BasicBlock *loadBlock = nullptr;
  llvm::BasicBlock *midBlock = nullptr;
  if (kind == CorrelatedEntryCaseKind::CrossBlockLoadWithStoreBlocked) {
    loadBlock = llvm::BasicBlock::Create(context, "bb_load", function);
    midBlock = llvm::BasicBlock::Create(context, "bb_mid_store", function);
  }

  llvm::IRBuilder<> builder(entry);
  llvm::Value *slot = nullptr;
  if (kind != CorrelatedEntryCaseKind::Ssa) {
    slot = builder.CreateAlloca(i64Type, nullptr, "slot");
  }
  (void)loadRegister(builder, r14, "R14", "r14_entry");
  llvm::Value *r8Value = loadRegister(builder, r8, "R8", "r8_entry");
  if (slot != nullptr) {
    builder.CreateStore(r8Value, slot);
  }
  llvm::Value *crossLoad = nullptr;
  if (kind == CorrelatedEntryCaseKind::CrossBlockLoadWithStoreBlocked) {
    // load 位于更早支配块 bb_load；随后经 bb_mid_store 对未知指针 store
    // 再到达 bb_p1，故 bb_p1 的条件不等于对栈槽的当场 load。
    builder.CreateBr(loadBlock);
    builder.SetInsertPoint(loadBlock);
    crossLoad = builder.CreateLoad(i64Type, slot, "slot_load_cross");
    llvm::Value *entryCond =
        builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
    builder.CreateCondBr(entryCond, midBlock, def);
    builder.SetInsertPoint(midBlock);
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), sink);
    builder.CreateBr(p1);
  } else {
    llvm::Value *entryCond =
        builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
    builder.CreateCondBr(entryCond, p1, def);
  }

  // 在当前插入点用同一条件（栈槽 load 或 R8 SSA 值）生成 eq 0 比较。
  auto makeCondition = [&]() -> llvm::Value * {
    llvm::Value *subject = r8Value;
    if (slot != nullptr) {
      subject = builder.CreateLoad(i64Type, slot, "slot_load");
    }
    return builder.CreateICmpEQ(
        subject, llvm::ConstantInt::get(i64Type, 0), "cond_eq0");
  };

  builder.SetInsertPoint(p1);
  if (kind == CorrelatedEntryCaseKind::LoadInconsistentPred) {
    builder.CreateCondBr(makeCondition(), pred, p2);
  } else if (kind ==
             CorrelatedEntryCaseKind::CrossBlockLoadWithStoreBlocked) {
    // bb_p1 条件复用 bb_load 的 load（load->getParent() != bb_p1）；
    // bb_mid_store 的 store 可能改写栈槽，不得按当场 load 证明。
    llvm::Value *crossCond = builder.CreateICmpEQ(
        crossLoad, llvm::ConstantInt::get(i64Type, 0), "cond_eq0_cross");
    builder.CreateCondBr(crossCond, pred, elseBlock);
  } else {
    builder.CreateCondBr(makeCondition(), pred, elseBlock);
  }

  builder.SetInsertPoint(def);
  storeRegister(builder, r14, llvm::ConstantInt::get(i64Type, 9), "R14");
  builder.CreateBr(kind == CorrelatedEntryCaseKind::LoadInconsistentPred
                       ? merge
                       : p2);

  builder.SetInsertPoint(p2);
  if (kind == CorrelatedEntryCaseKind::LoadInconsistentPred) {
    // 该前驱在条件为假时进入 bb_pred，与 bb_p1 的条件方向相反：
    // 两条前驱对同一栈槽的结论不一致，线程化必须放弃。
    builder.CreateCondBr(makeCondition(), elseBlock, pred);
  } else {
    builder.CreateCondBr(makeCondition(), pred, elseBlock);
  }

  builder.SetInsertPoint(elseBlock);
  storeRegister(builder, r14, llvm::ConstantInt::get(i64Type, 9), "R14");
  builder.CreateBr(use);

  builder.SetInsertPoint(pred);
  if (kind == CorrelatedEntryCaseKind::LoadStoreBlocked) {
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), sink);
    builder.CreateBr(merge);
  } else if (kind == CorrelatedEntryCaseKind::LoadInconsistentPred) {
    // bb_pred 以无关条件结尾（保留为独立汇合块，其两条前驱结论相反），
    // 证明必须在 bb_pred 处做全前驱回溯并因此失败。
    llvm::Value *predCond = builder.CreateLoad(
        llvm::Type::getInt1Ty(context), condition, "pred_cond");
    builder.CreateCondBr(predCond, merge, elseBlock);
  } else {
    builder.CreateBr(merge);
  }

  builder.SetInsertPoint(merge);
  builder.CreateBr(guard);

  builder.SetInsertPoint(guard);
  builder.CreateCondBr(makeCondition(), skip, use);

  builder.SetInsertPoint(use);
  llvm::Value *usedR14 = loadRegister(builder, r14, "R14", "r14_use");
  builder.CreateStore(usedR14, sink);
  builder.CreateBr(done);

  builder.SetInsertPoint(skip);
  builder.CreateBr(done);

  builder.SetInsertPoint(done);
  // 出口前先定义 R14：否则出口锚点会经汇合 PHI 真实使用入口值，
  // entry 在语义上仍然活跃（与本测试的意图相反）。
  storeRegister(builder, r14, llvm::ConstantInt::get(i64Type, 0), "R14");
  builder.CreateRetVoid();

  return CorrelatedEntryCase{function, r14, sink};
}

bool correlatedCaseHasSinkStore(llvm::Function &function,
                                llvm::GlobalVariable *sink) {
  for (const llvm::BasicBlock &block : function) {
    for (const llvm::Instruction &inst : block) {
      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand() == sink) {
          return true;
        }
      }
    }
  }
  return false;
}

// 正例 1：栈槽两级前驱相关分支（同 quote_name_buf 形态）必须消除
// notdec.reg.entry.*(@R14)。
bool testCorrelatedEntryPhiThreadingLoad() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-correlated-load", context);
  attachTestAbi(module);
  CorrelatedEntryCase testCase = buildCorrelatedEntryCase(
      module, CorrelatedEntryCaseKind::Load, "correlated_load_user");

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *function = module.getFunction("correlated_load_user");
  bool ok = expect(function != nullptr, "correlated load user missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(!hasBoundaryForUnit(
                   *function, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
                   testCase.R14),
               "correlated load case kept notdec.reg.entry(@R14)");
  ok &= expect(correlatedCaseHasSinkStore(*function, testCase.Sink),
               "correlated load case lost the R14 sink store");
  return ok && verifyOk(
                   module,
                   "module failed verifier after correlated load test");
}

// 正例 2：SSA 值（R8 入口值）直接作为两级前驱与守卫的同一条件时，
// 同样必须消除 notdec.reg.entry.*(@R14)。
bool testCorrelatedEntryPhiThreadingSsa() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-correlated-ssa", context);
  attachTestAbi(module);
  CorrelatedEntryCase testCase = buildCorrelatedEntryCase(
      module, CorrelatedEntryCaseKind::Ssa, "correlated_ssa_user");

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *function = module.getFunction("correlated_ssa_user");
  bool ok = expect(function != nullptr, "correlated SSA user missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(!hasBoundaryForUnit(
                   *function, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
                   testCase.R14),
               "correlated SSA case kept notdec.reg.entry(@R14)");
  ok &= expect(correlatedCaseHasSinkStore(*function, testCase.Sink),
               "correlated SSA case lost the R14 sink store");
  return ok && verifyOk(
                   module,
                   "module failed verifier after correlated SSA test");
}

// 负例 1：中间存在可能写内存的 store 时不得线程化，entry 必须保留。
bool testCorrelatedEntryPhiThreadingStoreBlocked() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-correlated-store-blocked", context);
  attachTestAbi(module);
  CorrelatedEntryCase testCase = buildCorrelatedEntryCase(
      module, CorrelatedEntryCaseKind::LoadStoreBlocked,
      "correlated_store_blocked_user");

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *function =
      module.getFunction("correlated_store_blocked_user");
  bool ok = expect(function != nullptr, "store-blocked user missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(hasBoundaryForUnit(
                   *function, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
                   testCase.R14),
               "store-blocked case lost notdec.reg.entry(@R14)");
  return ok && verifyOk(
                   module,
                   "module failed verifier after store-blocked test");
}

// 负例 2：一条前驱的条件方向相反（结论不一致）时不得线程化，entry 必须保留。
bool testCorrelatedEntryPhiThreadingInconsistentPred() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-correlated-inconsistent-pred", context);
  attachTestAbi(module);
  CorrelatedEntryCase testCase = buildCorrelatedEntryCase(
      module, CorrelatedEntryCaseKind::LoadInconsistentPred,
      "correlated_inconsistent_user");

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *function =
      module.getFunction("correlated_inconsistent_user");
  bool ok = expect(function != nullptr, "inconsistent-pred user missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(hasBoundaryForUnit(
                   *function, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
                   testCase.R14),
               "inconsistent-predecessor case lost notdec.reg.entry(@R14)");
  return ok && verifyOk(
                   module,
                   "module failed verifier after inconsistent-pred test");
}

// 负例 3：条件 load 位于更早支配块 bb_load，中间 bb_mid_store 对未知指针
// store 后再到达 bb_p1（load->getParent() != bb_p1）时不得线程化，
// notdec.reg.entry.*(@R14) 必须保留；只看 load 本块的写后检查会漏掉中间块。
bool testCorrelatedEntryPhiThreadingCrossBlockLoadWithStoreBlocked() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-correlated-cross-load-store-blocked",
                      context);
  attachTestAbi(module);
  CorrelatedEntryCase testCase = buildCorrelatedEntryCase(
      module, CorrelatedEntryCaseKind::CrossBlockLoadWithStoreBlocked,
      "correlated_cross_load_store_blocked_user");

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *function =
      module.getFunction("correlated_cross_load_store_blocked_user");
  bool ok = expect(function != nullptr, "cross-load-store-blocked user missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(hasBoundaryForUnit(
                   *function, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
                   testCase.R14),
               "cross-block-load-store-blocked case lost "
               "notdec.reg.entry(@R14)");
  return ok && verifyOk(
                   module,
                   "module failed verifier after cross-block-load-store-"
                   "blocked test");
}

// 负例 4：回边型不可约候选负例。S 条件进入 D1/EF，A1 写 R14 后进入 D1，
// D1 <-> DA 构成回边（DA 唯一前驱为 D1）；D1 有从 S 来的 correlated entry
// PHI，同时经 DA 形成自引用环路 PHI，且 S 与 D1 的分支条件同源，使 D1 的
// 守卫可从 S 证明必走 takenBB=DA。若对此形态做线程化，克隆链把 S 直接送到
// DA，绕过 D1，使 D1 的环路 PHI 在 DA 侧失去支配关系（多入口不可约环），
// 必须由回边支配守卫拒绝；模块必须通过 verifier 且保留 R14 入口边界。
bool testCorrelatedEntryPhiThreadingLoopBackDominance() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-correlated-loop-back", context);
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r8 = createRegisterGlobal(module, "R8");
  auto *condition = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "correlated_loop_cond");
  auto *condition2 = new llvm::GlobalVariable(
      module, llvm::Type::getInt1Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, "correlated_loop_cond2");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "correlated_loop_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "correlated_loop_back_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *s = llvm::BasicBlock::Create(context, "S", function);
  llvm::BasicBlock *a1 = llvm::BasicBlock::Create(context, "A1", function);
  llvm::BasicBlock *a2 = llvm::BasicBlock::Create(context, "A2", function);
  llvm::BasicBlock *ef = llvm::BasicBlock::Create(context, "EF", function);
  llvm::BasicBlock *d1 = llvm::BasicBlock::Create(context, "D1", function);
  llvm::BasicBlock *da = llvm::BasicBlock::Create(context, "DA", function);
  llvm::BasicBlock *merge = llvm::BasicBlock::Create(context, "M", function);

  llvm::IRBuilder<> builder(entry);
  (void)loadRegister(builder, r14, "R14", "r14_entry");
  llvm::Value *r8Entry = loadRegister(builder, r8, "R8", "r8_entry");
  llvm::Value *entryCond =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition, "cond");
  llvm::Value *entryCond2 =
      builder.CreateLoad(llvm::Type::getInt1Ty(context), condition2, "cond2");
  builder.CreateCondBr(entryCond, s, a1);

  builder.SetInsertPoint(s);
  llvm::Value *sCond = builder.CreateICmpEQ(
      r8Entry, llvm::ConstantInt::get(i64Type, 0), "cond_eq0_s");
  builder.CreateCondBr(sCond, d1, ef);

  builder.SetInsertPoint(a1);
  llvm::Value *a1Value = builder.CreateAdd(
      r8Entry, llvm::ConstantInt::get(i64Type, 1), "a1_value");
  storeRegister(builder, r14, a1Value, "R14");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), sink);
  builder.CreateCondBr(entryCond2, d1, a2);

  builder.SetInsertPoint(a2);
  llvm::Value *a2Value = builder.CreateAdd(
      r8Entry, llvm::ConstantInt::get(i64Type, 2), "a2_value");
  storeRegister(builder, r14, a2Value, "R14");
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 2), sink);
  builder.CreateBr(d1);

  builder.SetInsertPoint(ef);
  storeRegister(builder, r14, llvm::ConstantInt::get(i64Type, 0), "R14");
  builder.CreateBr(merge);

  builder.SetInsertPoint(d1);
  llvm::Value *d1Cond = builder.CreateICmpEQ(
      r8Entry, llvm::ConstantInt::get(i64Type, 0), "cond_eq0_d1");
  builder.CreateCondBr(d1Cond, da, merge);

  builder.SetInsertPoint(da);
  // 保留 DA 为独立回边块（否则空块会被 SimplifyCFG 折进 D1）。
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 1), sink);
  builder.CreateBr(d1);

  builder.SetInsertPoint(merge);
  llvm::Value *usedR14 = loadRegister(builder, r14, "R14", "r14_use");
  builder.CreateStore(usedR14, sink);
  storeRegister(builder, r14, llvm::ConstantInt::get(i64Type, 0), "R14");
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  bool ok = expect(function != nullptr, "loop-back user missing");
  if (function == nullptr) {
    return false;
  }
  ok &= expect(hasBoundaryForUnit(
                   *function, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
                   r14),
               "loop-back case lost notdec.reg.entry(@R14)");
  return ok && verifyOk(
                   module,
                   "module failed verifier after correlated loop-back test");
}

// 正例：x86-64 低 32 位写（notdec.partial_write.i64.i32(@R14, ..., 0)）
// 语义上是清零高 32 位的整寄存器写，不得给 @R14 引入 bit 32 假边界；
// 循环合流点必须是单个 i64 PHI，而不是 i32+i32 两片 PHI。
bool testLow32PartialWriteDoesNotSplitLoopPhi() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-low32-partial-write-no-split", context);
  attachTestAbi(module);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "low32_no_split_sink");
  auto *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, r14->getType(), i32Type, 64, 32);

  auto *functionType =
      llvm::FunctionType::get(voidType,
                              {i1Type, i1Type, i64Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "low32_partial_write_no_split", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *body =
      llvm::BasicBlock::Create(context, "body", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::BasicBlock *partial =
      llvm::BasicBlock::Create(context, "partial", function);

  llvm::IRBuilder<> entryBuilder(entry);
  storeRegister(entryBuilder, r14, function->getArg(2), "R14");
  entryBuilder.CreateCondBr(function->getArg(0), loop, partial);

  llvm::IRBuilder<> loopBuilder(loop);
  llvm::Value *current =
      loadRegister(loopBuilder, r14, "R14", "r14.current");
  llvm::Value *next = loopBuilder.CreateAdd(
      current, llvm::ConstantInt::get(i64Type, 8), "r14.next");
  storeRegister(loopBuilder, r14, next, "R14");
  loopBuilder.CreateCondBr(function->getArg(1), body, exit);

  llvm::IRBuilder<> bodyBuilder(body);
  storeRegister(bodyBuilder, r14, function->getArg(3), "R14");
  bodyBuilder.CreateBr(loop);

  llvm::IRBuilder<> exitBuilder(exit);
  llvm::Value *finalValue =
      loadRegister(exitBuilder, r14, "R14", "r14.final");
  exitBuilder.CreateStore(finalValue, sink);
  exitBuilder.CreateRetVoid();

  llvm::IRBuilder<> partialBuilder(partial);
  partialBuilder.CreateCall(
      partialWrite32,
      {r14, llvm::ConstantInt::get(i32Type, 7),
       llvm::ConstantInt::get(i64Type, 0)});
  partialBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten =
      module.getFunction("low32_partial_write_no_split");
  bool ok = expect(rewritten != nullptr,
                   "low32 partial write function missing");
  if (rewritten == nullptr) {
    return false;
  }
  unsigned r14PhiCount = 0;
  unsigned r14I32PhiCount = 0;
  llvm::PHINode *r14Phi = nullptr;
  bool metadataHasOffset = false;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
    if (phi == nullptr) {
      continue;
    }
    llvm::MDNode *metadata =
        phi->getMetadata("notdec.register.summary_ssa.phi");
    if (metadata == nullptr || metadata->getNumOperands() == 0) {
      continue;
    }
    auto *name = llvm::dyn_cast_or_null<llvm::MDString>(
        metadata->getOperand(0).get());
    if (name == nullptr || name->getString() != "name=R14") {
      continue;
    }
    ++r14PhiCount;
    if (phi->getType()->isIntegerTy(32)) {
      ++r14I32PhiCount;
    }
    if (phi->getType()->isIntegerTy(64)) {
      r14Phi = phi;
      llvm::ConstantInt *offset =
          metadata->getNumOperands() >= 2
              ? llvm::mdconst::dyn_extract<llvm::ConstantInt>(
                    metadata->getOperand(1))
              : nullptr;
      if (offset != nullptr && offset->getZExtValue() == 0) {
        metadataHasOffset = true;
      }
    }
  }
  ok &= expect(r14PhiCount == 1 && r14I32PhiCount == 0,
               "low32 partial write still split @R14 into i32 slice PHIs");
  ok &= expect(r14Phi != nullptr && r14Phi->getParent() == loop &&
                   r14Phi->getNumIncomingValues() == 2,
               "loop merge did not produce a single i64 @R14 PHI");
  ok &= expect(metadataHasOffset,
               "summary PHI metadata did not record i64 BitOffset 0");
  return ok && verifyOk(
                   module,
                   "module failed verifier after low32 partial write test");
}

// 正例：标量 64 位寄存器上的 partial_read（如 RSP 低 8 位 PF 读或 AL 读）不应
// 切分全函数的 RangeBoundaries：循环合流点必须保持单个 i64 PHI，且窄读在读点
// 直接从整宽值提取低 8 位。
bool testScalarPartialReadDoesNotSplitLoopPhi() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-scalar-partial-read-no-split", context);
  attachTestAbi(module);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink64 = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_read_no_split_sink64");
  auto *sink8 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "partial_read_no_split_sink8");
  auto *partialRead8 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, rax->getType(), i8Type, 64, 8);

  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i64Type, i64Type}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "scalar_partial_read_no_split", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> entryBuilder(entry);
  storeRegister(entryBuilder, rax, function->getArg(1), "RAX");
  entryBuilder.CreateBr(loop);

  llvm::IRBuilder<> loopBuilder(loop);
  llvm::Value *current =
      loadRegister(loopBuilder, rax, "RAX", "rax.current");
  llvm::Value *next = loopBuilder.CreateAdd(
      current, llvm::ConstantInt::get(i64Type, -4096), "rax.next");
  storeRegister(loopBuilder, rax, next, "RAX");
  llvm::Value *lowByte = loopBuilder.CreateCall(
      partialRead8, {rax, llvm::ConstantInt::get(i64Type, 0)}, "rax.low8");
  loopBuilder.CreateStore(lowByte, sink8);
  llvm::Value *done =
      loopBuilder.CreateICmpEQ(next, function->getArg(2), "loop.done");
  loopBuilder.CreateCondBr(done, exit, loop);

  llvm::IRBuilder<> exitBuilder(exit);
  llvm::Value *finalValue =
      loadRegister(exitBuilder, rax, "RAX", "rax.final");
  exitBuilder.CreateStore(finalValue, sink64);
  exitBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten =
      module.getFunction("scalar_partial_read_no_split");
  bool ok = expect(rewritten != nullptr,
                   "scalar partial read function missing");
  if (rewritten == nullptr) {
    return false;
  }
  unsigned i64PhiCount = 0;
  unsigned narrowPhiCount = 0;
  unsigned lshrCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getType()->isIntegerTy(64)) {
        ++i64PhiCount;
      } else if (phi->getType()->isIntegerTy()) {
        ++narrowPhiCount;
      }
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (binary->getOpcode() == llvm::Instruction::LShr) {
        ++lshrCount;
      }
    }
  }
  ok &= expect(i64PhiCount == 1 && narrowPhiCount == 0,
               "scalar partial_read split @RAX loop PHI into narrow slices");
  ok &= expect(lshrCount == 0,
               "scalar partial_read introduced spurious lshr on full-width loop");
  return ok && verifyOk(
                   module,
                   "module failed verifier after scalar partial_read test");
}

// 正例：x86-64 lifter 常见的成对 `partial_write.i64.i32(@REG, %v, 0)` +
// `partial_write.i64.i32(@REG, 0, 32)`（中间无同寄存器读写/调用）应折叠为单条
// 整宽 `store i64 (zext i32 %v to i64), ptr @REG`，不得把 bit 32 污染进
// RangeBoundaries 导致循环/合流点拆成 i32 + i32 切片 PHI。
bool testPairedLow32AndHigh32ZeroPartialWriteFoldsToFullStore() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-paired-low32-high32-zero-fold", context);
  attachTestAbi(module);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "paired_low32_sink");
  auto *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i32Type, 64, 32);

  auto *functionType =
      llvm::FunctionType::get(voidType, {i1Type, i1Type, i64Type, i32Type},
                              false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "paired_low32_high32_zero_no_split", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *loop =
      llvm::BasicBlock::Create(context, "loop", function);
  llvm::BasicBlock *body =
      llvm::BasicBlock::Create(context, "body", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::BasicBlock *partial =
      llvm::BasicBlock::Create(context, "partial", function);

  llvm::IRBuilder<> eb(entry);
  storeRegister(eb, rax, function->getArg(2), "RAX");
  eb.CreateCondBr(function->getArg(0), loop, partial);

  llvm::IRBuilder<> lb(loop);
  llvm::Value *current = loadRegister(lb, rax, "RAX", "rax.current");
  llvm::Value *next =
      lb.CreateAdd(current, llvm::ConstantInt::get(i64Type, 8), "rax.next");
  storeRegister(lb, rax, next, "RAX");
  lb.CreateCondBr(function->getArg(1), body, exit);

  llvm::IRBuilder<> bb(body);
  storeRegister(bb, rax, next, "RAX");
  bb.CreateBr(loop);

  llvm::IRBuilder<> xb(exit);
  llvm::Value *finalVal = loadRegister(xb, rax, "RAX", "rax.final");
  xb.CreateStore(finalVal, sink);
  xb.CreateRetVoid();

  llvm::IRBuilder<> pb(partial);
  pb.CreateCall(partialWrite32,
                {rax, function->getArg(3), llvm::ConstantInt::get(i64Type, 0)});
  // 模拟 lifter 中间插一条纯指令后再写高 32 位 0。
  (void)pb.CreateZExt(function->getArg(3), i64Type, "unrelated.zext");
  pb.CreateCall(partialWrite32,
                {rax, llvm::ConstantInt::get(i32Type, 0),
                 llvm::ConstantInt::get(i64Type, 32)});
  llvm::Value *afterPair = loadRegister(pb, rax, "RAX", "rax.after_pair");
  pb.CreateStore(afterPair, sink);
  pb.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten =
      module.getFunction("paired_low32_high32_zero_no_split");
  bool ok = expect(rewritten != nullptr,
                   "paired low32/high32 zero function missing");
  if (rewritten == nullptr) {
    return false;
  }
  unsigned i64PhiCount = 0;
  unsigned i32PhiCount = 0;
  unsigned lshrCount = 0;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
      if (phi->getType()->isIntegerTy(64)) {
        ++i64PhiCount;
      } else if (phi->getType()->isIntegerTy(32)) {
        ++i32PhiCount;
      }
    }
    if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if (bin->getOpcode() == llvm::Instruction::LShr) {
        ++lshrCount;
      }
    }
  }
  ok &= expect(i64PhiCount == 1 && i32PhiCount == 0,
               "paired low32 + high32=0 partial_write still split @RAX into i32 PHIs");
  ok &= expect(lshrCount == 0,
               "paired low32 + high32=0 partial_write left spurious lshr");
  return ok && verifyOk(
                   module,
                   "module failed verifier after paired low32/high32 zero test");
}

llvm::StoreInst *findStoreToGlobal(llvm::Function &function,
                                   llvm::Value *global) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == global) {
      return store;
    }
  }
  return nullptr;
}

// 混合指针 PHI：一条入边是普通内存指针，另一条是寄存器全局 @RAX。
// 非 critical edge 且 merge 块 load 前无副作用时，必须规范化为各前驱 load
// 加 value PHI；普通内存侧保持普通 load，寄存器侧暴露为可直接被局部 SSA
// 消费的寄存器读。
bool testCanonicalizeMixedPointerPhiLoad() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-pointer-phi-load", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_phi_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, regPred);

  builder.SetInsertPoint(memPred);
  llvm::Value *memPointer =
      builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
  builder.CreateBr(merge);

  builder.SetInsertPoint(regPred);
  llvm::Value *regValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 7), "reg.value");
  storeRegister(builder, rax, regValue, "RAX");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(memPointer, memPred);
  pointerPhi->addIncoming(rax, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_user");
  bool ok = expect(rewritten != nullptr, "mixed phi user function missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(!hasLoadFromPhiPointer(*rewritten),
               "mixed pointer PHI load was not canonicalized");
  llvm::StoreInst *sinkStore = findStoreToGlobal(*rewritten, sink);
  ok &= expect(sinkStore != nullptr, "mixed phi sink store missing");
  auto *valuePhi =
      sinkStore == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::PHINode>(sinkStore->getValueOperand());
  ok &= expect(valuePhi != nullptr,
               "mixed pointer PHI value did not become a value PHI");
  if (valuePhi != nullptr) {
    ok &= expect(valuePhi->getNumIncomingValues() == 2,
                 "mixed pointer PHI value PHI has wrong arity");
    unsigned memLoads = 0;
    unsigned regValues = 0;
    for (llvm::Value *incoming : valuePhi->incoming_values()) {
      auto *incomingLoad = llvm::dyn_cast<llvm::LoadInst>(incoming);
      if (incomingLoad != nullptr &&
          incomingLoad->getPointerOperand()->stripPointerCasts() != rax) {
        ++memLoads;
        ok &= expect(
            incomingLoad->getMetadata("notdec.register.access") == nullptr,
            "mixed phi ordinary memory load got register access metadata");
      } else if (incoming == regValue) {
        ++regValues;
      }
    }
    ok &= expect(memLoads == 1 && regValues == 1,
                 "mixed phi value PHI did not select ordinary load and "
                 "register SSA value");
  }
  ok &= expect(countRegisterLoads(*rewritten, "RAX") == 0,
               "mixed phi register load was not consumed by local SSA");
  return ok && verifyOk(
                   module,
                   "module failed verifier after mixed pointer PHI load test");
}

// 混合指针 PHI 的寄存器侧来自一次调用后的 @RAX（chroot O2/O3/Os 的实际
// 形态：reg 前驱调用 callee 后直接跳 merge）。规范化必须把 @RAX load 放在
// 该前驱调用之后，让局部 SSA 看见调用点后的寄存器读并保留 callee 返回槽。
bool testCanonicalizeMixedPointerPhiLoadAfterCall() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-pointer-phi-call", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  auto *calleeType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i64Type}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_call_sink");
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "mixed_phi_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeResult = calleeBuilder.CreateAdd(
      callee->getArg(0), llvm::ConstantInt::get(i64Type, 17), "callee.result");
  storeRegister(calleeBuilder, rax, calleeResult, "RAX");
  calleeBuilder.CreateRetVoid();

  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_phi_call_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, regPred);

  builder.SetInsertPoint(memPred);
  llvm::Value *memPointer =
      builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
  builder.CreateBr(merge);

  builder.SetInsertPoint(regPred);
  builder.CreateCall(calleeType, callee, {arg});
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(memPointer, memPred);
  pointerPhi->addIncoming(rax, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_call_user");
  bool ok = expect(rewritten != nullptr, "mixed phi call user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(!hasLoadFromPhiPointer(*rewritten),
               "mixed pointer PHI after call was not canonicalized");
  ok &= expect(countRegisterLoads(*rewritten, "RAX") == 0,
               "post-call RAX load behind mixed pointer PHI was not consumed");
  const llvm::CallInst *raxCallOut = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info && info->Kind ==
                    notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut &&
        info->Global == rax) {
      raxCallOut = call;
      break;
    }
  }
  ok &= expect(raxCallOut != nullptr,
               "mixed phi after call did not produce an RAX call_out boundary");
  if (raxCallOut != nullptr) {
    auto *producer =
        llvm::dyn_cast_or_null<llvm::CallBase>(raxCallOut->getPrevNode());
    ok &= expect(producer != nullptr && producer->getCalledFunction() == callee,
                 "RAX call_out is not immediately after the real callee call");
  }
  llvm::StoreInst *sinkStore = findStoreToGlobal(*rewritten, sink);
  auto *valuePhi =
      sinkStore == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::PHINode>(sinkStore->getValueOperand());
  ok &= expect(valuePhi != nullptr,
               "mixed phi after call did not form a value PHI");
  if (valuePhi != nullptr) {
    ok &= expect(valuePhi->getNumIncomingValues() == 2,
                 "mixed phi after call value PHI has wrong arity");
    bool sawMemLoad = false;
    bool sawCallOut = false;
    for (llvm::Value *incoming : valuePhi->incoming_values()) {
      if (auto *incomingLoad = llvm::dyn_cast<llvm::LoadInst>(incoming)) {
        if (incomingLoad->getPointerOperand()->stripPointerCasts() != rax) {
          sawMemLoad = true;
        }
      }
      if (raxCallOut != nullptr && incoming == raxCallOut) {
        sawCallOut = true;
      }
    }
    ok &= expect(sawMemLoad,
                 "mixed phi after call lost its ordinary memory load");
    ok &= expect(sawCallOut,
                 "mixed phi after call did not consume the post-call RAX value");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after mixed phi post-call test");
}

// 混合 select 的普通内存侧是带初始化的 alloca（可证明按原对齐/宽度可解引用），
// 可以在同位置双 load + value select 规范化。
bool testCanonicalizeMixedDereferenceableSelectLoad() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-select-pointer-load", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  rax->setAlignment(llvm::Align(8));
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_select_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_select_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  auto *slot = builder.CreateAlloca(i64Type, nullptr, "slot");
  slot->setAlignment(llvm::Align(8));
  builder.CreateStore(builder.CreateAdd(arg,
                                        llvm::ConstantInt::get(i64Type, 3)),
                      slot);
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  llvm::Value *pointerSelect =
      builder.CreateSelect(condition, slot, rax, "selected.pointer");
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerSelect, llvm::Align(8), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_select_user");
  bool ok = expect(rewritten != nullptr, "mixed select user function missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::StoreInst *sinkStore = findStoreToGlobal(*rewritten, sink);
  ok &= expect(sinkStore != nullptr, "mixed select sink store missing");
  auto *valueSelect =
      sinkStore == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::SelectInst>(sinkStore->getValueOperand());
  ok &= expect(valueSelect != nullptr,
               "dereferenceable mixed select was not split into value select");
  if (valueSelect != nullptr) {
    unsigned slotLoads = 0;
    for (llvm::Value *operand : valueSelect->operands()) {
      auto *operandLoad = llvm::dyn_cast<llvm::LoadInst>(operand);
      if (operandLoad != nullptr &&
          operandLoad->getPointerOperand()->stripPointerCasts() == slot) {
        ++slotLoads;
        ok &= expect(
            operandLoad->getMetadata("notdec.register.access") == nullptr,
            "mixed select ordinary memory load got register metadata");
      }
    }
    ok &= expect(slotLoads == 1,
                 "mixed select did not load the dereferenceable alloca side");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after mixed select pointer load test");
}

// 负例：普通内存指针入边来自一个有两个后继（merge 与其他块）的前驱块。
// 若把 load 下沉到该前驱块末，会在另一条后继路径上 speculative load；必须
// 拒绝整个规范化，保持原 load(phi ptr) 形态。
bool testMixedPointerPhiCriticalEdgeNotHoisted() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-critical-edge", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_critical_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_phi_critical_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *other =
      llvm::BasicBlock::Create(context, "other", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, regPred);

  builder.SetInsertPoint(memPred);
  llvm::Value *memPointer =
      builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
  llvm::Value *otherCondition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 1), "other.condition");
  builder.CreateCondBr(otherCondition, merge, other);

  builder.SetInsertPoint(regPred);
  llvm::Value *regValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 5), "reg.value");
  storeRegister(builder, rax, regValue, "RAX");
  builder.CreateBr(merge);

  builder.SetInsertPoint(other);
  builder.CreateRetVoid();

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(memPointer, memPred);
  pointerPhi->addIncoming(rax, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_critical_user");
  bool ok = expect(rewritten != nullptr, "critical edge user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(
      hasLoadFromPhiPointer(*rewritten),
      "critical-edge mixed pointer PHI was speculatively canonicalized");
  return ok && verifyOk(
                   module,
                   "module failed verifier after critical edge mixed phi test");
}

llvm::LoadInst *findLoadFromPhiPointer(llvm::Function &function) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load != nullptr &&
        llvm::isa<llvm::PHINode>(load->getPointerOperand())) {
      return load;
    }
  }
  return nullptr;
}

llvm::LoadInst *findLoadFromPointerMerge(llvm::Function &function) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    llvm::Value *pointer = load->getPointerOperand()->stripPointerCasts();
    if (llvm::isa<llvm::PHINode>(pointer) ||
        llvm::isa<llvm::SelectInst>(pointer)) {
      return load;
    }
  }
  return nullptr;
}

// 负例：原 load 与前驱块之间存在可能写内存的 store（或可能写内存/调用的
// call），把 load 提前到前驱块末会读到旧内存或提前产生副作用，必须拒绝。
bool testMixedPointerPhiSideEffectBeforeLoadNotHoisted() {
  for (bool useCall : {false, true}) {
    llvm::LLVMContext context;
    llvm::Module module("local-ssa-mixed-phi-side-effect", context);
    attachTestAbi(module);
    auto *i64Type = llvm::Type::getInt64Ty(context);
    auto *ptrType = llvm::PointerType::get(context, 0);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    auto *sink = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "mixed_phi_side_effect_sink");
    auto *sink2 = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "mixed_phi_side_effect_sink2");
    llvm::Function *effectCall = nullptr;
    if (useCall) {
      effectCall = llvm::Function::Create(
          voidType, llvm::GlobalValue::ExternalLinkage, "mixed_phi_effect_call",
          module);
    }
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        useCall ? "mixed_phi_call_user" : "mixed_phi_store_user", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *memPred =
        llvm::BasicBlock::Create(context, "mem_pred", function);
    llvm::BasicBlock *regPred =
        llvm::BasicBlock::Create(context, "reg_pred", function);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", function);

    llvm::IRBuilder<> builder(entry);
    llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
    llvm::Value *condition = builder.CreateICmpNE(
        arg, llvm::ConstantInt::get(i64Type, 0), "condition");
    builder.CreateCondBr(condition, memPred, regPred);

    builder.SetInsertPoint(memPred);
    llvm::Value *memPointer =
        builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
    builder.CreateBr(merge);

    builder.SetInsertPoint(regPred);
    llvm::Value *regValue = builder.CreateAdd(
        arg, llvm::ConstantInt::get(i64Type, 9), "reg.value");
    storeRegister(builder, rax, regValue, "RAX");
    builder.CreateBr(merge);

    builder.SetInsertPoint(merge);
    llvm::PHINode *pointerPhi =
        builder.CreatePHI(ptrType, 2, "selected.pointer");
    pointerPhi->addIncoming(memPointer, memPred);
    pointerPhi->addIncoming(rax, regPred);
    if (useCall) {
      builder.CreateCall(effectCall);
    } else {
      builder.CreateStore(llvm::ConstantInt::get(i64Type, 123), sink);
    }
    llvm::LoadInst *load = builder.CreateAlignedLoad(
        i64Type, pointerPhi, llvm::Align(1), "selected.value");
    builder.CreateStore(load, sink2);
    builder.CreateRetVoid();

    notdec::bin2llvm::runNativeLocalRegisterSSA(module);

    llvm::Function *rewritten = module.getFunction(
        useCall ? "mixed_phi_call_user" : "mixed_phi_store_user");
    bool ok =
        expect(rewritten != nullptr, "side-effect mixed phi user missing");
    if (rewritten == nullptr) {
      return false;
    }
    llvm::StoreInst *sink2Store = findStoreToGlobal(*rewritten, sink2);
    auto *remaining =
        sink2Store == nullptr
            ? nullptr
            : llvm::dyn_cast<llvm::LoadInst>(sink2Store->getValueOperand());
    if (remaining != nullptr) {
      llvm::Value *pointer = remaining->getPointerOperand();
      ok &= expect(llvm::isa<llvm::PHINode>(pointer) ||
                       llvm::isa<llvm::SelectInst>(pointer),
                   "mixed pointer PHI/select load lost its pointer merge");
    }
    ok &= expect(remaining != nullptr,
                 useCall
                     ? "mixed pointer PHI was hoisted across an intervening call"
                     : "mixed pointer PHI was hoisted across an intervening "
                       "store");
    if (remaining != nullptr) {
      bool seenSideEffect = false;
      for (llvm::Instruction &inst : *remaining->getParent()) {
        if (&inst == remaining) {
          break;
        }
        if (useCall ? llvm::isa<llvm::CallBase>(&inst)
                    : (llvm::isa<llvm::StoreInst>(&inst) &&
                       llvm::cast<llvm::StoreInst>(&inst)
                               ->getPointerOperand()
                               ->stripPointerCasts() == sink)) {
          seenSideEffect = true;
          break;
        }
      }
      ok &= expect(seenSideEffect,
                   "side-effect guard test lost the intervening instruction");
    }
    ok &= verifyOk(
        module,
        "module failed verifier after intervening side-effect mixed phi test");
    if (!ok) {
      return false;
    }
  }
  return true;
}

// 负例：混合 select 的普通内存侧不可证明可解引用（这里来自未知参数转换）。
// 不能在同块做 speculative load，必须保持原 load(select ptr)。
bool testMixedSelectUnknownPointerNotSpeculated() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-select-unknown", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_select_unknown_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_select_unknown_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  llvm::Value *unknownPointer =
      builder.CreateIntToPtr(arg, ptrType, "unknown.pointer");
  llvm::Value *pointerSelect = builder.CreateSelect(
      condition, unknownPointer, rax, "selected.pointer");
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerSelect, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten =
      module.getFunction("mixed_select_unknown_user");
  bool ok = expect(rewritten != nullptr, "unknown mixed select user missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::StoreInst *sinkStore = findStoreToGlobal(*rewritten, sink);
  ok &= expect(sinkStore != nullptr, "unknown mixed select sink store missing");
  auto *storedLoad =
      sinkStore == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::LoadInst>(sinkStore->getValueOperand());
  ok &= expect(storedLoad != nullptr,
               "unknown mixed select was speculatively rewritten");
  if (storedLoad != nullptr) {
    ok &= expect(llvm::isa<llvm::SelectInst>(
                     storedLoad->getPointerOperand()->stripPointerCasts()),
                 "unknown mixed select pointer load no longer selects pointer");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after unknown mixed select test");
}

// 负例：混合 phi 上的 volatile / atomic load 不能被规范化提前到前驱块末。
bool testMixedPointerPhiVolatileAtomicNotCanonicalized() {
  for (bool atomic : {false, true}) {
    llvm::LLVMContext context;
    llvm::Module module("local-ssa-mixed-phi-volatile-atomic", context);
    attachTestAbi(module);
    auto *i64Type = llvm::Type::getInt64Ty(context);
    auto *ptrType = llvm::PointerType::get(context, 0);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
    auto *sink = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "mixed_phi_volatile_sink");
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        atomic ? "mixed_phi_atomic_user" : "mixed_phi_volatile_user", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *memPred =
        llvm::BasicBlock::Create(context, "mem_pred", function);
    llvm::BasicBlock *regPred =
        llvm::BasicBlock::Create(context, "reg_pred", function);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", function);

    llvm::IRBuilder<> builder(entry);
    llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
    llvm::Value *condition = builder.CreateICmpNE(
        arg, llvm::ConstantInt::get(i64Type, 0), "condition");
    builder.CreateCondBr(condition, memPred, regPred);

    builder.SetInsertPoint(memPred);
    llvm::Value *memPointer =
        builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
    builder.CreateBr(merge);

    builder.SetInsertPoint(regPred);
    llvm::Value *regValue = builder.CreateAdd(
        arg, llvm::ConstantInt::get(i64Type, 11), "reg.value");
    storeRegister(builder, rax, regValue, "RAX");
    builder.CreateBr(merge);

    builder.SetInsertPoint(merge);
    llvm::PHINode *pointerPhi =
        builder.CreatePHI(ptrType, 2, "selected.pointer");
    pointerPhi->addIncoming(memPointer, memPred);
    pointerPhi->addIncoming(rax, regPred);
    llvm::LoadInst *load = builder.CreateAlignedLoad(
        i64Type, pointerPhi, llvm::Align(1), "selected.value");
    if (atomic) {
      load->setAtomic(llvm::AtomicOrdering::Monotonic);
    } else {
      load->setVolatile(true);
    }
    builder.CreateStore(load, sink);
    builder.CreateRetVoid();

    notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
    options.RunStandardSimplification = false;
    notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

    llvm::Function *rewritten = module.getFunction(
        atomic ? "mixed_phi_atomic_user" : "mixed_phi_volatile_user");
    bool ok = expect(rewritten != nullptr,
                     "volatile/atomic mixed phi user missing");
    if (rewritten == nullptr) {
      return false;
    }
    llvm::LoadInst *remaining = findLoadFromPhiPointer(*rewritten);
    ok &= expect(remaining != nullptr,
                 atomic ? "atomic mixed pointer PHI load was canonicalized"
                        : "volatile mixed pointer PHI load was canonicalized");
    if (remaining != nullptr) {
      ok &= expect(atomic ? remaining->isAtomic() : remaining->isVolatile(),
                   "volatile/atomic mixed phi load lost its ordering");
    }
    ok &= verifyOk(
        module,
        "module failed verifier after volatile/atomic mixed phi test");
    if (!ok) {
      return false;
    }
  }
  return true;
}

// B1：switch 多个 case 指向同一 merge 块时，同一前驱块贡献多条 PHI incoming
// 项；必须按 pred 复用同一条 load，且最终 value PHI 通过 verifier。
bool testMixedPointerPhiSwitchDuplicatePredDedup() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-switch-dup-pred", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_switch_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_phi_switch_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *switchPred =
      llvm::BasicBlock::Create(context, "switch_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *memPointer =
      builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, switchPred, regPred);

  builder.SetInsertPoint(switchPred);
  llvm::SwitchInst *switchInst = builder.CreateSwitch(arg, merge, 2);
  switchInst->addCase(llvm::ConstantInt::get(i64Type, 1), merge);
  switchInst->addCase(llvm::ConstantInt::get(i64Type, 2), merge);

  builder.SetInsertPoint(regPred);
  llvm::Value *regValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 3), "reg.value");
  storeRegister(builder, rax, regValue, "RAX");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 4, "selected.pointer");
  // switch default + 两个 case 全部指向 merge，同一前驱块有 3 条边。
  pointerPhi->addIncoming(memPointer, switchPred);
  pointerPhi->addIncoming(memPointer, switchPred);
  pointerPhi->addIncoming(memPointer, switchPred);
  pointerPhi->addIncoming(rax, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_switch_user");
  bool ok = expect(rewritten != nullptr, "switch mixed phi user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(!hasLoadFromPhiPointer(*rewritten),
               "switch duplicate-pred mixed phi load was not canonicalized");
  unsigned switchPredLoads = 0;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    if (inst.getParent() != nullptr &&
        inst.getParent()->getName() == "switch_pred" &&
        llvm::isa<llvm::LoadInst>(&inst)) {
      ++switchPredLoads;
    }
  }
  ok &= expect(switchPredLoads == 1,
               "switch duplicate predecessor emitted multiple loads");
  return ok &&
         verifyOk(module,
                  "module failed verifier after switch duplicate-pred mixed "
                  "phi test");
}

// B2：invoke 作为混合 PHI 注册入边的前驱终结指令时必须拒绝，不能在 invoke
// 之前插入 @RAX load 而读到调用前旧值。
bool testMixedPointerPhiInvokePredecessorRejected() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-invoke", context);
  attachTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_invoke_sink");

  auto *calleeType =
      llvm::FunctionType::get(i64Type, {i64Type}, false);
  llvm::Function *callee = llvm::Function::Create(
      calleeType, llvm::GlobalValue::InternalLinkage, "mixed_invoke_callee",
      module);
  llvm::BasicBlock *calleeEntry =
      llvm::BasicBlock::Create(context, "entry", callee);
  llvm::IRBuilder<> calleeBuilder(calleeEntry);
  llvm::Value *calleeResult = calleeBuilder.CreateAdd(
      callee->getArg(0), llvm::ConstantInt::get(i64Type, 5), "callee.result");
  storeRegister(calleeBuilder, rax, calleeResult, "RAX");
  calleeBuilder.CreateRet(calleeResult);

  auto *personalityType = llvm::FunctionType::get(
      i32Type, {i32Type, i32Type, i64Type, ptrType, ptrType}, false);
  llvm::Function *personality = llvm::Function::Create(
      personalityType, llvm::GlobalValue::ExternalLinkage,
      "__gxx_personality_v0", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_phi_invoke_user",
      module);
  function->setPersonalityFn(personality);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *invokePred =
      llvm::BasicBlock::Create(context, "invoke_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);
  llvm::BasicBlock *lpad =
      llvm::BasicBlock::Create(context, "lpad", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *memPointer =
      builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, invokePred);

  builder.SetInsertPoint(memPred);
  builder.CreateBr(merge);

  builder.SetInsertPoint(invokePred);
  builder.CreateInvoke(calleeType, callee, merge, lpad, {arg});

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(memPointer, memPred);
  pointerPhi->addIncoming(rax, invokePred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  builder.SetInsertPoint(lpad);
  auto *lpType =
      llvm::StructType::get(context, llvm::ArrayRef<llvm::Type *>{
                                         ptrType, i32Type});
  llvm::LandingPadInst *landingPad =
      builder.CreateLandingPad(lpType, 0, "lp");
  landingPad->setCleanup(true);
  builder.CreateResume(landingPad);

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_invoke_user");
  bool ok = expect(rewritten != nullptr, "invoke mixed phi user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(hasLoadFromPhiPointer(*rewritten),
               "invoke predecessor mixed phi was hoisted before invoke");
  return ok &&
         verifyOk(module,
                  "module failed verifier after invoke mixed phi test");
}

// B2：callbr 定义普通指针并作为混合 PHI 入边时，终结指令不是安全纯跳转，
// 必须拒绝规范化。
bool testMixedPointerPhiCallBrPredecessorRejected() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-callbr", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_callbr_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_phi_callbr_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *callbrPred =
      llvm::BasicBlock::Create(context, "callbr_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *fallthrough =
      llvm::BasicBlock::Create(context, "fallthrough", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, callbrPred, regPred);

  builder.SetInsertPoint(callbrPred);
  auto *asmType = llvm::FunctionType::get(ptrType, {}, false);
  llvm::InlineAsm *asmCallee =
      llvm::InlineAsm::get(asmType, "", "=r,!i", true);
  llvm::BasicBlock *indirectDests[] = {merge};
  llvm::CallBrInst *callbr = builder.CreateCallBr(
      asmType, asmCallee, fallthrough, indirectDests);

  builder.SetInsertPoint(regPred);
  llvm::Value *regValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 7), "reg.value");
  storeRegister(builder, rax, regValue, "RAX");
  builder.CreateBr(merge);

  builder.SetInsertPoint(fallthrough);
  builder.CreateRetVoid();

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(callbr, callbrPred);
  pointerPhi->addIncoming(rax, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_callbr_user");
  bool ok = expect(rewritten != nullptr, "callbr mixed phi user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(hasLoadFromPhiPointer(*rewritten),
               "callbr predecessor mixed phi was hoisted before callbr");
  return ok &&
         verifyOk(module,
                  "module failed verifier after callbr mixed phi test");
}

// B2：混合 PHI 的寄存器入边前驱有 2 个后继（critical edge）时也必须拒绝，
// 不能把 @RAX load 提前到分叉前而 speculative 到另一条后继路径。
bool testMixedPointerPhiRegisterCriticalEdgeRejected() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-reg-critical", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_reg_critical_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "mixed_phi_reg_critical_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *other =
      llvm::BasicBlock::Create(context, "other", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, regPred);

  builder.SetInsertPoint(memPred);
  llvm::Value *memPointer =
      builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
  builder.CreateBr(merge);

  builder.SetInsertPoint(regPred);
  llvm::Value *regValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 5), "reg.value");
  storeRegister(builder, rax, regValue, "RAX");
  llvm::Value *sideCondition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 1), "side.condition");
  builder.CreateCondBr(sideCondition, merge, other);

  builder.SetInsertPoint(other);
  builder.CreateRetVoid();

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(memPointer, memPred);
  pointerPhi->addIncoming(rax, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten =
      module.getFunction("mixed_phi_reg_critical_user");
  bool ok = expect(rewritten != nullptr, "reg critical mixed phi user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(hasLoadFromPhiPointer(*rewritten),
               "register-edge critical-edge mixed phi was canonicalized");
  return ok &&
         verifyOk(module,
                  "module failed verifier after register critical-edge mixed "
                  "phi test");
}

// B3：phi 与 load 之间的 sdiv 可能除零 trap，不能为了提前 load 而越过它。
bool testMixedPointerPhiDivisionBeforeLoadRejected() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-div", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_div_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mixed_phi_div_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, regPred);

  builder.SetInsertPoint(memPred);
  llvm::Value *memPointer =
      builder.CreateIntToPtr(arg, ptrType, "mem.pointer");
  builder.CreateBr(merge);

  builder.SetInsertPoint(regPred);
  llvm::Value *regValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 9), "reg.value");
  storeRegister(builder, rax, regValue, "RAX");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(memPointer, memPred);
  pointerPhi->addIncoming(rax, regPred);
  builder.CreateSDiv(llvm::ConstantInt::get(i64Type, 1), arg, "trap.div");
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_div_user");
  bool ok = expect(rewritten != nullptr, "division mixed phi user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(hasLoadFromPhiPointer(*rewritten),
               "mixed phi load was hoisted across a trapping sdiv");
  return ok &&
         verifyOk(module,
                  "module failed verifier after division mixed phi test");
}

// 纯直接寄存器 PHI：merge 块在 load(phi ptr @R14, @R15) 之前只读取其它
// 寄存器（load @RAX）并写入不在 incomingGlobals 中的直接寄存器全局
// （store @RDI/@RSI）。不同寄存器全局在 LLVM IR 中互不别名，这些指令不
// 改变 @R14/@R15，load 必须能前移为 `.regphi`。
bool testCanonicalizeRegisterPointerPhiLoadAcrossOtherRegisterAccesses() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-register-phi-other-register-access", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "register_phi_other_access_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "register_phi_other_access_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *leftPred =
      llvm::BasicBlock::Create(context, "left_pred", function);
  llvm::BasicBlock *rightPred =
      llvm::BasicBlock::Create(context, "right_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, leftPred, rightPred);

  builder.SetInsertPoint(leftPred);
  llvm::Value *leftValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 11), "left.value");
  storeRegister(builder, r14, leftValue, "R14");
  builder.CreateBr(merge);

  builder.SetInsertPoint(rightPred);
  llvm::Value *rightValue = builder.CreateAdd(
      arg, llvm::ConstantInt::get(i64Type, 23), "right.value");
  storeRegister(builder, r15, rightValue, "R15");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(r14, leftPred);
  pointerPhi->addIncoming(r15, rightPred);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x1234), rdi);
  llvm::Value *savedRax = builder.CreateLoad(i64Type, rax, "saved.rax");
  builder.CreateStore(savedRax, rsi);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(4), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t rewritten =
      notdec::bin2llvm::canonicalizeRegisterPointerPhiLoads(module, units);
  llvm::Function *rewrittenFunction =
      module.getFunction("register_phi_other_access_user");
  bool ok = expect(rewrittenFunction != nullptr,
                   "register phi other access user missing");
  if (rewrittenFunction == nullptr) {
    return false;
  }
  ok &= expect(rewritten == 1,
               "direct register phi load was not canonicalized across stores "
               "to other register globals");
  ok &= expect(!hasLoadFromPhiPointer(*rewrittenFunction),
               "direct register phi load was not hoisted across stores to "
               "other register globals");
  llvm::PHINode *regPhi = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*rewrittenFunction)) {
    auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst);
    if (phi != nullptr && phi->getName().contains(".regphi")) {
      regPhi = phi;
    }
  }
  ok &= expect(regPhi != nullptr && regPhi->getNumIncomingValues() == 2,
               "hoisted direct register phi load did not become .regphi");
  return ok && verifyOk(
                   module,
                   "module failed verifier after direct register phi other "
                   "register access test");
}

// 负例：merge 块在 load(phi ptr @R14, @R15) 之前写入 incomingGlobals 中的
// @R14，提前 load 会读到旧值，必须拒绝。
bool testRegisterPointerPhiLoadAcrossIncomingStoreRejected() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-register-phi-incoming-store", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
  llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "register_phi_incoming_store_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "register_phi_incoming_store_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *leftPred =
      llvm::BasicBlock::Create(context, "left_pred", function);
  llvm::BasicBlock *rightPred =
      llvm::BasicBlock::Create(context, "right_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, leftPred, rightPred);

  builder.SetInsertPoint(leftPred);
  storeRegister(builder, r14, arg, "R14");
  builder.CreateBr(merge);

  builder.SetInsertPoint(rightPred);
  storeRegister(builder, r15, arg, "R15");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(r14, leftPred);
  pointerPhi->addIncoming(r15, rightPred);
  builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x5678), r14);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(4), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t rewritten =
      notdec::bin2llvm::canonicalizeRegisterPointerPhiLoads(module, units);
  llvm::Function *rewrittenFunction =
      module.getFunction("register_phi_incoming_store_user");
  bool ok =
      expect(rewrittenFunction != nullptr,
             "incoming store register phi user missing");
  if (rewrittenFunction == nullptr) {
    return false;
  }
  ok &= expect(rewritten == 0,
               "direct register phi load was canonicalized across a store to "
               "an incoming register global");
  ok &= expect(
      hasLoadFromPhiPointer(*rewrittenFunction),
      "direct register phi load was hoisted across a store to an incoming "
      "register global");
  return ok && verifyOk(
                   module,
                   "module failed verifier after incoming register store "
                   "guard test");
}

// 负例：merge 块在 load(phi ptr @R14, @R15) 之前有未知指针 store 或普通
// call，必须保守拒绝前移。
bool testRegisterPointerPhiLoadAcrossUnknownStoreOrCallRejected() {
  for (bool useCall : {false, true}) {
    llvm::LLVMContext context;
    llvm::Module module("local-ssa-register-phi-side-effect", context);
    attachTestAbi(module);
    auto *i64Type = llvm::Type::getInt64Ty(context);
    auto *ptrType = llvm::PointerType::get(context, 0);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *r14 = createRegisterGlobal(module, "R14");
    llvm::GlobalVariable *r15 = createRegisterGlobal(module, "R15");
    auto *sink = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "register_phi_side_effect_sink");
    llvm::Function *effectCall = nullptr;
    if (useCall) {
      effectCall = llvm::Function::Create(
          voidType, llvm::GlobalValue::ExternalLinkage,
          "register_phi_effect_call", module);
    }
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        useCall ? "register_phi_call_user" : "register_phi_store_user",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::BasicBlock *leftPred =
        llvm::BasicBlock::Create(context, "left_pred", function);
    llvm::BasicBlock *rightPred =
        llvm::BasicBlock::Create(context, "right_pred", function);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", function);

    llvm::IRBuilder<> builder(entry);
    llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
    llvm::Value *condition = builder.CreateICmpNE(
        arg, llvm::ConstantInt::get(i64Type, 0), "condition");
    llvm::AllocaInst *unknownSlot =
        useCall ? nullptr
                : builder.CreateAlloca(i64Type, nullptr, "unknown.slot");
    builder.CreateCondBr(condition, leftPred, rightPred);

    builder.SetInsertPoint(leftPred);
    builder.CreateBr(merge);

    builder.SetInsertPoint(rightPred);
    builder.CreateBr(merge);

    builder.SetInsertPoint(merge);
    llvm::PHINode *pointerPhi =
        builder.CreatePHI(ptrType, 2, "selected.pointer");
    pointerPhi->addIncoming(r14, leftPred);
    pointerPhi->addIncoming(r15, rightPred);
    if (useCall) {
      builder.CreateCall(effectCall);
    } else {
      builder.CreateStore(llvm::ConstantInt::get(i64Type, 0x9abc),
                          unknownSlot);
    }
    llvm::LoadInst *load = builder.CreateAlignedLoad(
        i64Type, pointerPhi, llvm::Align(4), "selected.value");
    builder.CreateStore(load, sink);
    builder.CreateRetVoid();

    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    uint64_t rewritten =
        notdec::bin2llvm::canonicalizeRegisterPointerPhiLoads(module, units);
    llvm::Function *rewrittenFunction = module.getFunction(
        useCall ? "register_phi_call_user" : "register_phi_store_user");
    bool ok = expect(rewrittenFunction != nullptr,
                     "side-effect register phi user missing");
    if (rewrittenFunction == nullptr) {
      return false;
    }
    ok &= expect(rewritten == 0,
                 useCall
                     ? "direct register phi load was canonicalized across a "
                       "call"
                     : "direct register phi load was canonicalized across a "
                       "store to an unknown pointer");
    ok &= expect(
        hasLoadFromPhiPointer(*rewrittenFunction),
        useCall ? "direct register phi load was hoisted across a call"
                : "direct register phi load was hoisted across a store to an "
                  "unknown pointer");
    ok &= verifyOk(
        module,
        "module failed verifier after register phi side-effect guard test");
    if (!ok) {
      return false;
    }
  }
  return true;
}

// B4：混合 select 的寄存器侧 @RAX align 1 不满足 load align 8，必须拒绝拆分。
bool testMixedSelectInsufficientRegisterAlignmentNotSplit() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-select-reg-align", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  rax->setAlignment(llvm::Align(1));
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_select_reg_align_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "mixed_select_reg_align_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  auto *slot = builder.CreateAlloca(i64Type, nullptr, "slot");
  slot->setAlignment(llvm::Align(8));
  builder.CreateStore(
      builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 3)), slot);
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  llvm::Value *pointerSelect =
      builder.CreateSelect(condition, slot, rax, "selected.pointer");
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerSelect, llvm::Align(8), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten =
      module.getFunction("mixed_select_reg_align_user");
  bool ok = expect(rewritten != nullptr,
                   "mixed select reg align user missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::StoreInst *sinkStore = findStoreToGlobal(*rewritten, sink);
  auto *storedLoad =
      sinkStore == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::LoadInst>(sinkStore->getValueOperand());
  ok &= expect(storedLoad != nullptr,
               "under-aligned register side mixed select was split");
  if (storedLoad != nullptr) {
    ok &= expect(
        llvm::isa<llvm::SelectInst>(
            storedLoad->getPointerOperand()->stripPointerCasts()),
        "under-aligned mixed select pointer load lost its select");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after select reg align test");
}

// B4：extern_weak 寄存器全局即使声明 align 8 也不可证明可解引用，必须拒绝。
bool testMixedSelectExternWeakRegisterNotSplit() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-select-reg-weak", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  auto *weakRax = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalWeakLinkage, nullptr,
      "RAX_WEAK");
  weakRax->setAlignment(llvm::Align(8));
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "space=register"),
      llvm::MDString::get(context, "offset=0"),
      llvm::MDString::get(context, "size=8"),
      llvm::MDString::get(context, "name=RAX_WEAK"),
  };
  weakRax->setMetadata("notdec.register", llvm::MDNode::get(context, fields));
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_select_reg_weak_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "mixed_select_reg_weak_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  auto *slot = builder.CreateAlloca(i64Type, nullptr, "slot");
  slot->setAlignment(llvm::Align(8));
  builder.CreateStore(
      builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 3)), slot);
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  llvm::Value *pointerSelect =
      builder.CreateSelect(condition, slot, weakRax, "selected.pointer");
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerSelect, llvm::Align(8), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten =
      module.getFunction("mixed_select_reg_weak_user");
  bool ok =
      expect(rewritten != nullptr, "mixed select weak reg user missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::StoreInst *sinkStore = findStoreToGlobal(*rewritten, sink);
  auto *storedLoad =
      sinkStore == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::LoadInst>(sinkStore->getValueOperand());
  ok &= expect(storedLoad != nullptr,
               "extern_weak register mixed select was split");
  if (storedLoad != nullptr) {
    ok &= expect(
        llvm::isa<llvm::SelectInst>(
            storedLoad->getPointerOperand()->stripPointerCasts()),
        "extern_weak mixed select pointer load lost its select");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after select weak reg test");
}

// B5：混合 PHI 入边是 select ptr @RAX, @RBX 时，worklist 必须继续处理
// 新插入的 load，递归展开干净。
bool testCanonicalizeMixedPhiSelectIncomingWorklist() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-select-worklist", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_select_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "mixed_phi_select_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  storeRegister(builder, rax,
                builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 1)),
                "RAX");
  storeRegister(builder, rbx,
                builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 2)),
                "RBX");
  storeRegister(builder, rcx,
                builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 3)),
                "RCX");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, regPred);

  builder.SetInsertPoint(memPred);
  llvm::Value *pointerSelect =
      builder.CreateSelect(condition, rax, rbx, "register.pointer");
  builder.CreateBr(merge);

  builder.SetInsertPoint(regPred);
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(pointerSelect, memPred);
  pointerPhi->addIncoming(rcx, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("mixed_phi_select_user");
  bool ok = expect(rewritten != nullptr, "select worklist phi user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(findLoadFromPointerMerge(*rewritten) == nullptr,
               "worklist left a load from select in mixed phi incoming");
  ok &= expect(countRegisterLoads(*rewritten, "RAX") == 0 &&
                   countRegisterLoads(*rewritten, "RBX") == 0 &&
                   countRegisterLoads(*rewritten, "RCX") == 0,
               "select worklist register loads were not consumed");
  return ok &&
         verifyOk(module,
                  "module failed verifier after select worklist mixed phi test");
}

// B5：嵌套 select(select(@RAX, @RBX), @RCX) 入边必须经 worklist 逐层
// 递归展开，最终不残留任何 load(select ptr)。
bool testCanonicalizeMixedPhiNestedSelectIncomingWorklist() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-phi-nested-select", context);
  attachTestAbi(module);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "mixed_phi_nested_select_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "mixed_phi_nested_select_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *memPred =
      llvm::BasicBlock::Create(context, "mem_pred", function);
  llvm::BasicBlock *regPred =
      llvm::BasicBlock::Create(context, "reg_pred", function);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  storeRegister(builder, rax,
                builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 1)),
                "RAX");
  storeRegister(builder, rbx,
                builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 2)),
                "RBX");
  storeRegister(builder, rcx,
                builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 3)),
                "RCX");
  storeRegister(builder, rdx,
                builder.CreateAdd(arg, llvm::ConstantInt::get(i64Type, 4)),
                "RDX");
  llvm::Value *condition = builder.CreateICmpNE(
      arg, llvm::ConstantInt::get(i64Type, 0), "condition");
  builder.CreateCondBr(condition, memPred, regPred);

  builder.SetInsertPoint(memPred);
  llvm::Value *inner = builder.CreateSelect(condition, rax, rbx, "inner");
  llvm::Value *outer = builder.CreateSelect(condition, inner, rcx, "outer");
  builder.CreateBr(merge);

  builder.SetInsertPoint(regPred);
  llvm::Value *regSelect =
      builder.CreateSelect(condition, rax, rdx, "reg.select");
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "selected.pointer");
  pointerPhi->addIncoming(outer, memPred);
  pointerPhi->addIncoming(regSelect, regPred);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      i64Type, pointerPhi, llvm::Align(1), "selected.value");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten =
      module.getFunction("mixed_phi_nested_select_user");
  bool ok = expect(rewritten != nullptr, "nested select phi user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(findLoadFromPointerMerge(*rewritten) == nullptr,
               "worklist left a nested load from select");
  ok &= expect(countRegisterLoads(*rewritten, "RAX") == 0 &&
                   countRegisterLoads(*rewritten, "RBX") == 0 &&
                   countRegisterLoads(*rewritten, "RCX") == 0 &&
                   countRegisterLoads(*rewritten, "RDX") == 0,
               "nested select worklist register loads were not consumed");
  return ok && verifyOk(
                   module,
                   "module failed verifier after nested select worklist test");
}

// 三个 planned range 的当前定义都是同一宽值上的标准 trunc / lshr+trunc
// 位段提取时，整宽读取应直接还原为源值，而不是再拼出 part_insert 链。
bool testLocalCommonExtractSourceRecovery() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-common-extract", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *source = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_extract_source");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_extract_sink");
  llvm::Function *partialWrite8 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i8Type, 64, 8);
  llvm::Function *partialWrite24 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i24Type, 64, 24);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i32Type, 64, 32);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "common_extract_fold", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *src = builder.CreateLoad(i64Type, source, "src");
  llvm::Value *lo = builder.CreateTrunc(src, i8Type, "lo");
  builder.CreateCall(partialWrite8, {rax, lo, builder.getInt64(0)});
  llvm::Value *shr8 = builder.CreateLShr(
      src, llvm::ConstantInt::get(i64Type, 8), "shr8");
  llvm::Value *mid = builder.CreateTrunc(shr8, i24Type, "mid");
  builder.CreateCall(partialWrite24, {rax, mid, builder.getInt64(8)});
  llvm::Value *shr32 = builder.CreateLShr(
      src, llvm::ConstantInt::get(i64Type, 32), "shr32");
  llvm::Value *hi = builder.CreateTrunc(shr32, i32Type, "hi");
  builder.CreateCall(partialWrite32, {rax, hi, builder.getInt64(32)});
  llvm::Value *full = builder.CreateLoad(i64Type, rax, "full");
  builder.CreateStore(full, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten = module.getFunction("common_extract_fold");
  llvm::StoreInst *store =
      rewritten == nullptr ? nullptr : findStoreToGlobal(*rewritten, sink);
  llvm::LoadInst *storedLoad =
      store == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
  bool directSource =
      storedLoad != nullptr &&
      storedLoad->getPointerOperand()->stripPointerCasts() == source;
  return expect(store != nullptr, "sink store missing") &&
         expect(directSource,
                "common trunc/lshr extracts were not folded back to source") &&
         verifyOk(module,
                  "module failed verifier after common extract fold");
}

// 源只有 32 位、高 32 位是零常量时，整宽读取应还原为 zext 源。
bool testLocalCommonExtractSourceZeroExtend() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-common-extract-zext", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *source = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_extract_source32");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_extract_zext_sink");
  llvm::Function *partialWrite8 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i8Type, 64, 8);
  llvm::Function *partialWrite24 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i24Type, 64, 24);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i32Type, 64, 32);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "common_extract_zext_fold", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *src = builder.CreateLoad(i32Type, source, "src32");
  llvm::Value *lo = builder.CreateTrunc(src, i8Type, "lo");
  builder.CreateCall(partialWrite8, {rax, lo, builder.getInt64(0)});
  llvm::Value *shr8 = builder.CreateLShr(
      src, llvm::ConstantInt::get(i32Type, 8), "shr8");
  llvm::Value *mid = builder.CreateTrunc(shr8, i24Type, "mid");
  builder.CreateCall(partialWrite24, {rax, mid, builder.getInt64(8)});
  builder.CreateCall(
      partialWrite32,
      {rax, llvm::ConstantInt::get(i32Type, 0), builder.getInt64(32)});
  llvm::Value *full = builder.CreateLoad(i64Type, rax, "full");
  builder.CreateStore(full, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten = module.getFunction("common_extract_zext_fold");
  llvm::StoreInst *store =
      rewritten == nullptr ? nullptr : findStoreToGlobal(*rewritten, sink);
  auto *zext =
      store == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::ZExtInst>(store->getValueOperand());
  auto *sourceLoad =
      zext == nullptr
          ? nullptr
          : llvm::dyn_cast<llvm::LoadInst>(zext->getOperand(0));
  bool zeroExtended =
      sourceLoad != nullptr &&
      sourceLoad->getPointerOperand()->stripPointerCasts() == source;
  return expect(store != nullptr, "sink store missing") &&
         expect(zeroExtended,
                "32-bit source with zero upper range was not zext-folded") &&
         verifyOk(module,
                  "module failed verifier after zero-extend extract fold");
}

// 负例：来源不同、提取偏移不匹配、上段零常量非零时都不能折叠。
bool testLocalCommonExtractSourceNegativeCases() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-common-extract-negative", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i24Type = llvm::IntegerType::get(context, 24);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto *sourceA = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_negative_a");
  auto *sourceB = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_negative_b");
  auto *source32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_negative_32");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "common_negative_sink");
  llvm::Function *partialWrite8 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i8Type, 64, 8);
  llvm::Function *partialWrite24 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i24Type, 64, 24);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rax->getType(), i32Type, 64, 32);
  auto *voidType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  auto buildFunction = [&](const char *name, int mode) {
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, name, module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", function);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *srcA = builder.CreateLoad(i64Type, sourceA, "srcA");
    llvm::Value *srcB = builder.CreateLoad(i64Type, sourceB, "srcB");
    llvm::Value *src32 = builder.CreateLoad(i32Type, source32, "src32");
    llvm::Value *lo = nullptr;
    llvm::Value *mid = nullptr;
    llvm::Value *hi = nullptr;
    if (mode == 0) {
      // 不同来源混拼。
      lo = builder.CreateTrunc(srcA, i8Type, "lo");
      llvm::Value *shrB = builder.CreateLShr(
          srcB, llvm::ConstantInt::get(i64Type, 8), "shrB");
      mid = builder.CreateTrunc(shrB, i24Type, "mid");
      llvm::Value *shrA = builder.CreateLShr(
          srcA, llvm::ConstantInt::get(i64Type, 32), "shrA");
      hi = builder.CreateTrunc(shrA, i32Type, "hi");
    } else if (mode == 1) {
      // [8:32) 的值不是源上 lshr 8 的提取，偏移映射不一致。
      lo = builder.CreateTrunc(srcA, i8Type, "lo");
      mid = builder.CreateTrunc(srcA, i24Type, "mid");
      llvm::Value *shrA = builder.CreateLShr(
          srcA, llvm::ConstantInt::get(i64Type, 32), "shrA");
      hi = builder.CreateTrunc(shrA, i32Type, "hi");
    } else {
      // 高 32 位常量非零：不能把结果当作 32 位源的 zext。
      lo = builder.CreateTrunc(src32, i8Type, "lo");
      llvm::Value *shr32 = builder.CreateLShr(
          src32, llvm::ConstantInt::get(i32Type, 8), "shr32");
      mid = builder.CreateTrunc(shr32, i24Type, "mid");
      hi = llvm::ConstantInt::get(i32Type, 1);
    }
    builder.CreateCall(partialWrite8, {rax, lo, builder.getInt64(0)});
    builder.CreateCall(partialWrite24, {rax, mid, builder.getInt64(8)});
    builder.CreateCall(partialWrite32, {rax, hi, builder.getInt64(32)});
    llvm::Value *full = builder.CreateLoad(i64Type, rax, "full");
    builder.CreateStore(full, sink);
    builder.CreateRetVoid();
    return function;
  };
  llvm::Function *mismatchedSource =
      buildFunction("common_mismatched_source", 0);
  llvm::Function *mismatchedOffset =
      buildFunction("common_mismatched_offset", 1);
  llvm::Function *nonzeroUpper = buildFunction("common_nonzero_upper", 2);

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  auto findLoadFrom = [](llvm::Function *function, llvm::Value *global) {
    if (function == nullptr) {
      return static_cast<llvm::Value *>(nullptr);
    }
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load != nullptr &&
          load->getPointerOperand()->stripPointerCasts() == global) {
        return static_cast<llvm::Value *>(load);
      }
    }
    return static_cast<llvm::Value *>(nullptr);
  };
  auto checkNotFolded = [&](llvm::Function *function,
                            llvm::ArrayRef<llvm::Value *> forbiddenLoads) {
    llvm::StoreInst *store =
        function == nullptr ? nullptr : findStoreToGlobal(*function, sink);
    llvm::Value *stored =
        store == nullptr ? nullptr : store->getValueOperand();
    bool ok = expect(stored != nullptr, "negative sink store missing");
    if (!ok) {
      return false;
    }
    for (llvm::Value *forbidden : forbiddenLoads) {
      ok &= expect(stored != forbidden,
                   "negative case unexpectedly folded to source load");
    }
    ok &= expect(!llvm::isa<llvm::LoadInst>(stored),
                 "negative case unexpectedly folded to a memory load");
    ok &= expect(!llvm::isa<llvm::ZExtInst>(stored),
                 "negative case unexpectedly folded to a zext");
    return ok;
  };
  llvm::Function *rewrittenSource =
      module.getFunction("common_mismatched_source");
  llvm::Function *rewrittenOffset =
      module.getFunction("common_mismatched_offset");
  llvm::Function *rewrittenUpper =
      module.getFunction("common_nonzero_upper");
  llvm::Value *loadA = findLoadFrom(rewrittenSource, sourceA);
  llvm::Value *loadB = findLoadFrom(rewrittenSource, sourceB);
  llvm::Value *loadOffsetA = findLoadFrom(rewrittenOffset, sourceA);
  llvm::Value *load32 = findLoadFrom(rewrittenUpper, source32);
  bool ok = true;
  ok &= checkNotFolded(rewrittenSource, {loadA, loadB});
  ok &= checkNotFolded(rewrittenOffset, {loadOffsetA});
  ok &= checkNotFolded(rewrittenUpper, {load32});
  return ok && verifyOk(
                   module,
                   "module failed verifier after common extract negatives");
}

bool checkSysRegIntrinsicAttributes(llvm::Module &module,
                                    llvm::StringRef readName,
                                    llvm::StringRef writeName,
                                    llvm::Type *valueType) {
  llvm::Function *readFunction = module.getFunction(readName);
  llvm::Function *writeFunction = module.getFunction(writeName);
  bool ok = expect(readFunction != nullptr && writeFunction != nullptr,
                   "sysreg intrinsic declarations are missing");
  if (readFunction != nullptr) {
    ok &= expect(readFunction->getReturnType() == valueType &&
                     readFunction->arg_empty(),
                 "sysreg read intrinsic signature mismatch");
    ok &= expect(readFunction->getMemoryEffects() ==
                     llvm::MemoryEffects::inaccessibleMemOnly(
                         llvm::ModRefInfo::Ref),
                 "sysreg read intrinsic is not inaccessiblemem: read");
    ok &= expect(readFunction->hasFnAttribute(llvm::Attribute::NoUnwind) &&
                     readFunction->hasFnAttribute(llvm::Attribute::WillReturn),
                 "sysreg read intrinsic lost nounwind/willreturn");
  }
  if (writeFunction != nullptr) {
    ok &= expect(writeFunction->getReturnType()->isVoidTy() &&
                     writeFunction->arg_size() == 1 &&
                     writeFunction->getArg(0)->getType() == valueType,
                 "sysreg write intrinsic signature mismatch");
    ok &= expect(writeFunction->getMemoryEffects() ==
                     llvm::MemoryEffects::inaccessibleMemOnly(
                         llvm::ModRefInfo::Mod),
                 "sysreg write intrinsic is not inaccessiblemem: write");
    ok &= expect(writeFunction->hasFnAttribute(llvm::Attribute::NoUnwind) &&
                     writeFunction->hasFnAttribute(llvm::Attribute::WillReturn),
                 "sysreg write intrinsic lost nounwind/willreturn");
  }
  return ok;
}

bool testLocalFpcrSysRegCanonicalization() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-fpcr-sysreg", context);
  attachTestAbi(module);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i2Type = llvm::IntegerType::get(context, 2);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fpcr_sysreg_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *user = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "fpcr_sysreg_user", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *fullRead = loadRegister(builder, fpcr, "fpcr", "fpcr.full");
  llvm::Function *partialRead1 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, fpcr->getType(), i1Type, 64, 1);
  llvm::Value *bit11 = builder.CreateCall(
      partialRead1, {fpcr, llvm::ConstantInt::get(i64Type, 11)},
      "fpcr.bit11");
  llvm::Function *partialRead2 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, fpcr->getType(), i2Type, 64, 2);
  llvm::Value *mode = builder.CreateCall(
      partialRead2, {fpcr, llvm::ConstantInt::get(i64Type, 22)},
      "fpcr.rmode");
  storeRegister(builder, fpcr, llvm::ConstantInt::get(i64Type, 0x400000),
                "fpcr");
  llvm::Function *partialWrite =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, fpcr->getType(), i8Type, 64, 8);
  builder.CreateCall(partialWrite,
                     {fpcr, llvm::ConstantInt::get(i8Type, 0x5a),
                      llvm::ConstantInt::get(i64Type, 8)});
  llvm::Value *combined = builder.CreateXor(
      fullRead, builder.CreateZExt(bit11, i64Type, "bit11.wide"),
      "fpcr.read.xor1");
  combined = builder.CreateXor(
      combined, builder.CreateZExt(mode, i64Type, "rmode.wide"),
      "fpcr.read.xor2");
  builder.CreateStore(combined, sink);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  bool ok = expect(module.getGlobalVariable("fpcr") == nullptr,
                   "fpcr register global was not erased");
  ok &= checkSysRegIntrinsicAttributes(
      module, "notdec.sysreg.read.fpcr", "notdec.sysreg.write.fpcr", i64Type);
  llvm::Function *readFunction =
      module.getFunction("notdec.sysreg.read.fpcr");
  llvm::Function *writeFunction =
      module.getFunction("notdec.sysreg.write.fpcr");
  llvm::Function *rewritten = module.getFunction("fpcr_sysreg_user");
  ok &= expect(rewritten != nullptr, "fpcr_sysreg_user function is missing");
  if (rewritten != nullptr) {
    unsigned readCalls = 0;
    unsigned writeCalls = 0;
    bool residualPartial = false;
    for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || call->getCalledFunction() == nullptr) {
        continue;
      }
      if (call->getCalledFunction() == readFunction) {
        ++readCalls;
      } else if (call->getCalledFunction() == writeFunction) {
        ++writeCalls;
      } else if (call->getCalledFunction()->getName().starts_with(
                     "notdec.partial_")) {
        residualPartial = true;
      }
    }
    // 整读 1 + bit 11/22 partial_read 2 + partial_write 读旧值 1。
    ok &= expect(readCalls == 4,
                 "fpcr reads were not canonicalized into sysreg read calls");
    // 整写 1 + partial_write 1。
    ok &= expect(writeCalls == 2,
                 "fpcr writes were not canonicalized into sysreg write calls");
    ok &= expect(!residualPartial,
                 "fpcr kept a partial_read/partial_write intrinsic call");
  }
  return ok &&
         verifyOk(module, "module failed verifier after fpcr sysreg test");
}

bool testLocalFpsrAndMxcsrSysRegCanonicalization() {
  bool ok = true;
  {
    llvm::LLVMContext context;
    llvm::Module module("local-ssa-fpsr-sysreg", context);
    attachTestAbi(module);
    auto *i64Type = llvm::Type::getInt64Ty(context);
    llvm::GlobalVariable *fpsr = createRegisterGlobal(module, "fpsr");
    auto *sink = new llvm::GlobalVariable(
        module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "fpsr_sysreg_sink");
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *user = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, "fpsr_sysreg_user",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", user);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *value = loadRegister(builder, fpsr, "fpsr", "fpsr.entry");
    builder.CreateStore(value, sink);
    storeRegister(builder, fpsr, llvm::ConstantInt::get(i64Type, 0x81),
                  "fpsr");
    builder.CreateRetVoid();

    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
    ok &= expect(module.getGlobalVariable("fpsr") == nullptr,
                 "fpsr register global was not erased");
    ok &= checkSysRegIntrinsicAttributes(
        module, "notdec.sysreg.read.fpsr", "notdec.sysreg.write.fpsr",
        i64Type);
    ok &= expect(findCallToName(*user, "notdec.sysreg.read.fpsr") != nullptr,
                 "fpsr read was not rewritten to notdec.sysreg.read.fpsr");
    ok &= expect(findCallToName(*user, "notdec.sysreg.write.fpsr") != nullptr,
                 "fpsr write was not rewritten to notdec.sysreg.write.fpsr");
    ok &= verifyOk(module,
                   "module failed verifier after fpsr sysreg test");
  }
  {
    llvm::LLVMContext context;
    llvm::Module module("local-ssa-mxcsr-sysreg", context);
    attachTestAbi(module);
    auto *i32Type = llvm::Type::getInt32Ty(context);
    llvm::GlobalVariable *mxcsr =
        createRegisterGlobal(module, "MXCSR", i32Type, 0, 4);
    auto *sink = new llvm::GlobalVariable(
        module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "mxcsr_sysreg_sink");
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::Function *user = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, "mxcsr_sysreg_user",
        module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", user);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *value = loadRegister(builder, mxcsr, "MXCSR", "mxcsr.entry");
    builder.CreateStore(value, sink);
    storeRegister(builder, mxcsr, llvm::ConstantInt::get(i32Type, 0x1f80),
                  "MXCSR", 4);
    builder.CreateRetVoid();

    (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
    ok &= expect(module.getGlobalVariable("MXCSR") == nullptr,
                 "MXCSR register global was not erased");
    ok &= checkSysRegIntrinsicAttributes(
        module, "notdec.sysreg.read.mxcsr", "notdec.sysreg.write.mxcsr",
        i32Type);
    ok &= expect(findCallToName(*user, "notdec.sysreg.read.mxcsr") != nullptr,
                 "MXCSR read was not rewritten to notdec.sysreg.read.mxcsr");
    ok &= expect(findCallToName(*user, "notdec.sysreg.write.mxcsr") != nullptr,
                 "MXCSR write was not rewritten to notdec.sysreg.write.mxcsr");
    ok &= verifyOk(module,
                   "module failed verifier after MXCSR sysreg test");
  }
  return ok;
}

bool testLocalFpcrPartialBitOps() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-fpcr-partial-bitops", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i2Type = llvm::IntegerType::get(context, 2);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fpcr_partial_bits_sink");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *userType = llvm::FunctionType::get(voidType->getReturnType(),
                                           {i64Type}, false);
  llvm::Function *user = llvm::Function::Create(
      userType, llvm::GlobalValue::InternalLinkage, "fpcr_partial_bits_user",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);

  llvm::Function *partialRead2 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, fpcr->getType(), i2Type, 64, 2);
  llvm::Value *mode = builder.CreateCall(
      partialRead2, {fpcr, llvm::ConstantInt::get(i64Type, 22)},
      "fpcr.rmode");
  builder.CreateStore(builder.CreateZExt(mode, i64Type, "fpcr.mode.wide"),
                      sink);

  llvm::Function *partialWrite1 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, fpcr->getType(), i1Type, 64, 1);
  llvm::Value *bit =
      builder.CreateTrunc(user->getArg(0), i1Type, "fpcr.in.bit");
  builder.CreateCall(
      partialWrite1,
      {fpcr, bit, llvm::ConstantInt::get(i64Type, 11)});
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  user = module.getFunction("fpcr_partial_bits_user");
  llvm::Function *readFunction =
      module.getFunction("notdec.sysreg.read.fpcr");
  llvm::Function *writeFunction =
      module.getFunction("notdec.sysreg.write.fpcr");
  bool ok = expect(module.getGlobalVariable("fpcr") == nullptr,
                   "fpcr register global was not erased");
  ok &= checkSysRegIntrinsicAttributes(
      module, "notdec.sysreg.read.fpcr", "notdec.sysreg.write.fpcr", i64Type);
  ok &= expect(user != nullptr && readFunction != nullptr &&
                   writeFunction != nullptr,
               "fpcr partial bit-ops functions are missing");
  if (user == nullptr || readFunction == nullptr ||
      writeFunction == nullptr) {
    return false;
  }

  auto isReadCall = [&](llvm::Value *value) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    return call != nullptr && call->getCalledFunction() == readFunction;
  };
  auto isConstant = [](llvm::Value *value, uint64_t expected) {
    auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value);
    return constant != nullptr && constant->getBitWidth() == 64 &&
           constant->getZExtValue() == expected;
  };

  bool sawShift22 = false;
  bool sawTruncI2 = false;
  bool sawClearMask = false;
  llvm::Value *clearedValue = nullptr;
  bool sawShl11 = false;
  llvm::Value *shiftedValue = nullptr;
  bool sawMergedOr = false;
  llvm::Value *mergedValue = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(*user)) {
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (binary != nullptr && binary->getOpcode() == llvm::Instruction::LShr &&
        isConstant(binary->getOperand(1), 22) &&
        isReadCall(binary->getOperand(0))) {
      sawShift22 = true;
      for (llvm::User *use : binary->users()) {
        auto *trunc = llvm::dyn_cast<llvm::TruncInst>(use);
        if (trunc != nullptr && trunc->getType() == i2Type) {
          sawTruncI2 = true;
        }
      }
    }
    if (binary != nullptr && binary->getOpcode() == llvm::Instruction::And &&
        isConstant(binary->getOperand(1), 0xFFFFFFFFFFFFF7FFULL) &&
        isReadCall(binary->getOperand(0))) {
      sawClearMask = true;
      clearedValue = binary;
    }
    if (binary != nullptr && binary->getOpcode() == llvm::Instruction::Shl &&
        isConstant(binary->getOperand(1), 11)) {
      sawShl11 = true;
      shiftedValue = binary;
    }
  }
  for (llvm::Instruction &inst : llvm::instructions(*user)) {
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (binary == nullptr || binary->getOpcode() != llvm::Instruction::Or ||
        clearedValue == nullptr || shiftedValue == nullptr) {
      continue;
    }
    bool hasCleared = binary->getOperand(0) == clearedValue ||
                      binary->getOperand(1) == clearedValue;
    llvm::Value *other =
        binary->getOperand(0) == clearedValue ? binary->getOperand(1)
                                              : binary->getOperand(0);
    if (!hasCleared) {
      continue;
    }
    bool hasShifted = other == shiftedValue;
    if (auto *maskAnd = llvm::dyn_cast<llvm::BinaryOperator>(other)) {
      if (maskAnd->getOpcode() == llvm::Instruction::And &&
          (isConstant(maskAnd->getOperand(1), 0x800ULL) ||
           isConstant(maskAnd->getOperand(0), 0x800ULL))) {
        llvm::Value *masked =
            isConstant(maskAnd->getOperand(1), 0x800ULL)
                ? maskAnd->getOperand(0)
                : maskAnd->getOperand(1);
        hasShifted = masked == shiftedValue;
      }
    }
    if (hasShifted) {
      sawMergedOr = true;
      mergedValue = binary;
    }
  }
  ok &= expect(sawShift22 && sawTruncI2,
               "partial_read offset 22 width 2 did not lower to lshr 22 + "
               "trunc i2");
  ok &= expect(sawClearMask,
               "partial_write offset 11 width 1 did not clear ~fieldMask");
  ok &= expect(sawShl11,
               "partial_write offset 11 width 1 did not shift by 11");
  ok &= expect(sawMergedOr,
               "partial_write offset 11 width 1 did not merge with or");
  const llvm::CallInst *writeCall = findCallToName(
      *user, "notdec.sysreg.write.fpcr");
  ok &= expect(writeCall != nullptr && writeCall->arg_size() == 1 &&
                   writeCall->getArgOperand(0) == mergedValue,
               "partial_write did not feed the merged value to "
               "notdec.sysreg.write.fpcr");
  return ok &&
         verifyOk(module,
                  "module failed verifier after fpcr partial bit-ops test");
}

bool testLocalFpcrSubWidthStoreReadModifyWrite() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-fpcr-subwidth-store", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *userType = llvm::FunctionType::get(voidType->getReturnType(),
                                           {i32Type}, false);
  llvm::Function *user = llvm::Function::Create(
      userType, llvm::GlobalValue::InternalLinkage,
      "fpcr_subwidth_store_user", module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(user->getArg(0), fpcr);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  user = module.getFunction("fpcr_subwidth_store_user");
  bool ok = expect(module.getGlobalVariable("fpcr") == nullptr,
                   "fpcr register global was not erased");
  ok &= checkSysRegIntrinsicAttributes(
      module, "notdec.sysreg.read.fpcr", "notdec.sysreg.write.fpcr", i64Type);
  ok &= expect(user != nullptr,
               "fpcr_subwidth_store_user function is missing");
  if (user == nullptr) {
    return false;
  }
  const llvm::CallInst *readCall =
      findCallToName(*user, "notdec.sysreg.read.fpcr");
  const llvm::CallInst *writeCall =
      findCallToName(*user, "notdec.sysreg.write.fpcr");
  ok &= expect(readCall != nullptr && writeCall != nullptr,
               "sub-width store did not emit sysreg read/write pair");
  if (readCall == nullptr || writeCall == nullptr) {
    return false;
  }
  auto *merged =
      llvm::dyn_cast<llvm::BinaryOperator>(writeCall->getArgOperand(0));
  ok &= expect(merged != nullptr &&
                   merged->getOpcode() == llvm::Instruction::Or,
               "sub-width store did not merge via or");
  if (merged == nullptr) {
    return false;
  }
  auto isClearedOldHigh = [&](llvm::Value *value) {
    auto *andInst = llvm::dyn_cast<llvm::BinaryOperator>(value);
    if (andInst == nullptr ||
        andInst->getOpcode() != llvm::Instruction::And) {
      return false;
    }
    bool sawRead = false;
    bool sawKeepMask = false;
    for (llvm::Value *operand : andInst->operands()) {
      if (operand == readCall) {
        sawRead = true;
      }
      auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand);
      if (constant != nullptr && constant->getBitWidth() == 64 &&
          constant->getZExtValue() == 0xFFFFFFFF00000000ULL) {
        sawKeepMask = true;
      }
    }
    return sawRead && sawKeepMask;
  };
  auto isZextI32 = [&](llvm::Value *value) {
    auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value);
    return zext != nullptr && zext->getSrcTy()->isIntegerTy(32) &&
           zext->getType() == i64Type;
  };
  ok &= expect((isClearedOldHigh(merged->getOperand(0)) &&
                isZextI32(merged->getOperand(1))) ||
                   (isClearedOldHigh(merged->getOperand(1)) &&
                    isZextI32(merged->getOperand(0))),
               "sub-width store did not preserve high 32 bits via "
               "and+zext+or");
  return ok && verifyOk(
                   module,
                   "module failed verifier after fpcr sub-width store test");
}

bool testLocalFpcrEscapingUseSkipped() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-fpcr-escape", context);
  attachTestAbi(module);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *fpcr = createRegisterGlobal(module, "fpcr");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "fpcr_escape_sink");
  auto *opaqueType = llvm::FunctionType::get(voidType->getReturnType(),
                                             {ptrType}, false);
  llvm::Function *opaque = llvm::Function::Create(
      opaqueType, llvm::GlobalValue::ExternalLinkage, "opaque", module);
  llvm::Function *user = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "fpcr_escape_user",
      module);
  llvm::BasicBlock *entry = llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *loaded = loadRegister(builder, fpcr, "fpcr", "fpcr.load");
  builder.CreateStore(loaded, sink);
  storeRegister(builder, fpcr, llvm::ConstantInt::get(i64Type, 0x400000),
                "fpcr");
  builder.CreateCall(opaque, {fpcr});
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  user = module.getFunction("fpcr_escape_user");
  bool ok = expect(module.getGlobalVariable("fpcr") != nullptr,
                   "fpcr escaping global was conservatively kept but erased");
  ok &= expect(user != nullptr, "fpcr_escape_user function is missing");
  bool sawSysRegCall = false;
  bool sawSysRegDeclaration = false;
  for (llvm::Function &function : module) {
    if (function.getName().starts_with("notdec.sysreg.")) {
      sawSysRegDeclaration = true;
    }
  }
  if (user != nullptr) {
    bool sawOpaqueCall = false;
    for (llvm::Instruction &inst : llvm::instructions(*user)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || call->getCalledFunction() == nullptr) {
        continue;
      }
      llvm::StringRef calleeName = call->getCalledFunction()->getName();
      if (calleeName.starts_with("notdec.sysreg.")) {
        sawSysRegCall = true;
      }
      if (calleeName == "opaque") {
        sawOpaqueCall = true;
        ok &= expect(call->arg_size() == 1 &&
                         call->getArgOperand(0) == fpcr,
                     "opaque call lost its escaping @fpcr operand");
      }
    }
    ok &= expect(sawOpaqueCall, "opaque escaping call disappeared");
  }
  ok &= expect(!sawSysRegDeclaration && !sawSysRegCall,
               "escaping @fpcr was partially rewritten to notdec.sysreg.*");
  return ok &&
         verifyOk(module,
                  "module failed verifier after fpcr escaping-use test");
}

// 大基本块内的寄存器读写：覆盖相邻读写与跨数百条指令的远距离读写，
// 验证不依赖 Instruction::comesBefore 的块内顺序判断保持局部 SSA 正确。
bool testLocalLargeBasicBlockOrdering() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-large-block", context);
  attachTestAbi(module);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  auto makeSink = [&](llvm::StringRef name) {
    return new llvm::GlobalVariable(
        module, llvm::Type::getInt64Ty(context), false,
        llvm::GlobalValue::ExternalLinkage, nullptr, name);
  };
  llvm::GlobalVariable *farSink = makeSink("large_block_far_sink");
  llvm::GlobalVariable *nearSink = makeSink("large_block_near_sink");
  llvm::GlobalVariable *tailSink = makeSink("large_block_tail_sink");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage, "large_block_user",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);

  llvm::Value *input = loadRegister(builder, rdi, "RDI", "input");
  llvm::Value *pad = builder.CreateAdd(
      input, llvm::ConstantInt::get(i64, 1), "pad_init");
  for (unsigned index = 0; index < 256; ++index) {
    pad = builder.CreateAdd(
        pad, llvm::ConstantInt::get(i64, index + 3),
        "pad_" + std::to_string(index));
  }
  // 跨距写 → 读：写与读之间隔着数百条指令。
  storeRegister(builder, rax, pad, "RAX");
  for (unsigned index = 0; index < 256; ++index) {
    pad = builder.CreateXor(
        pad, llvm::ConstantInt::get(i64, index * 2 + 5),
        "far_pad_" + std::to_string(index));
  }
  llvm::Value *farRead = loadRegister(builder, rax, "RAX", "far_read");
  builder.CreateStore(farRead, farSink);

  // 相邻写 → 读：紧邻的写后读必须取到刚写入的值。
  llvm::Value *next = builder.CreateAdd(
      farRead, llvm::ConstantInt::get(i64, 7), "near_value");
  storeRegister(builder, rax, next, "RAX");
  llvm::Value *nearRead = loadRegister(builder, rax, "RAX", "near_read");
  builder.CreateStore(nearRead, nearSink);

  // 相邻写 → 跨距读：再次用与上方无关的长区间验证块尾附近的顺序判断。
  storeRegister(builder, rax, builder.CreateAdd(
                                  pad, llvm::ConstantInt::get(i64, 11),
                                  "tail_value"),
                "RAX");
  for (unsigned index = 0; index < 256; ++index) {
    pad = builder.CreateSub(
        pad, llvm::ConstantInt::get(i64, index + 1),
        "tail_pad_" + std::to_string(index));
  }
  llvm::Value *tailRead = loadRegister(builder, rax, "RAX", "tail_read");
  builder.CreateStore(tailRead, tailSink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten = module.getFunction("large_block_user");
  bool ok = true;
  ok &= expect(rewritten != nullptr, "large block user function missing");
  if (rewritten != nullptr) {
    ok &= expect(countRegisterLoads(*rewritten, "RAX") == 0,
                 "large-block RAX reads were not SSA-ized");
    ok &= expect(countRegisterLoads(*rewritten, "RDI") == 0,
                 "large-block RDI reads were not replaced by boundaries");
    ok &= expect(countRegisterStores(*rewritten, "RAX") == 0,
                 "large-block RAX stores were not all consumed");
    bool sawFarStore = false;
    bool sawNearStore = false;
    bool sawTailStore = false;
    for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        llvm::Value *ptr = store->getPointerOperand()->stripPointerCasts();
        sawFarStore |= ptr == farSink;
        sawNearStore |= ptr == nearSink;
        sawTailStore |= ptr == tailSink;
      }
    }
    ok &= expect(sawFarStore && sawNearStore && sawTailStore,
                 "large-block sink stores missing");
    ok &= expect(!moduleHasUsedFunctionNamed(
                     module, "notdec.reg.insert.i64.i64"),
                 "large-block read fell back to opaque reg.insert");
  }
  return ok && verifyOk(module,
                        "module failed verifier after large-block ordering");
}

unsigned countSelectInsts(const llvm::Function &function) {
  unsigned count = 0;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    if (llvm::isa<llvm::SelectInst>(inst)) {
      ++count;
    }
  }
  return count;
}

bool hasCttzStoreToGlobal(const llvm::Function &function,
                          llvm::GlobalVariable *global) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr ||
        store->getPointerOperand()->stripPointerCasts() != global) {
      continue;
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(store->getValueOperand());
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getIntrinsicID() ==
            llvm::Intrinsic::cttz) {
      return true;
    }
  }
  return false;
}

// 正例 1：复现 Os/factor::prime2_p 的 128-bit 减法链（RDI != 0 且
// RSI - 1 == 0 => RDI + sext(RSI == 0) != 0）。bb_372f 的 bsf 零源守卫
// select 必须被消去，结果直接取 cttz，且 @RCX 不再留下入口边界读。
bool testDominatedBitscanZeroGuardPrime2Chain() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-bitscan-prime2-chain", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RCX"});
  auto *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_prime2_sink");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "bitscan_prime2_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *bb3716 =
      llvm::BasicBlock::Create(context, "bb_3716", function);
  llvm::BasicBlock *bb36d9 =
      llvm::BasicBlock::Create(context, "bb_36d9", function);
  llvm::BasicBlock *bb36f5 =
      llvm::BasicBlock::Create(context, "bb_36f5", function);
  llvm::BasicBlock *bb372f =
      llvm::BasicBlock::Create(context, "bb_372f", function);
  llvm::BasicBlock *done =
      llvm::BasicBlock::Create(context, "done", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *rdiArg = loadRegister(builder, rdi, "RDI", "RDI.arg");
  llvm::Value *rsiArg = loadRegister(builder, rsi, "RSI", "RSI.arg");
  llvm::Value *entryZero = builder.CreateICmpEQ(
      rdiArg, llvm::ConstantInt::get(i64, 0), "entry.iszero");
  builder.CreateCondBr(entryZero, bb3716, bb36d9);

  builder.SetInsertPoint(bb3716);
  builder.CreateStore(llvm::ConstantInt::get(i64, 0), sink);
  builder.CreateBr(done);

  builder.SetInsertPoint(bb36d9);
  llvm::Value *rsiZero = builder.CreateICmpEQ(
      rsiArg, llvm::ConstantInt::get(i64, 0), "rsi.iszero");
  llvm::Value *neg = builder.CreateSExt(rsiZero, i64, "neg");
  llvm::Value *hi = builder.CreateAdd(rdiArg, neg, "hi");
  llvm::Value *lo = builder.CreateAdd(
      rsiArg, llvm::ConstantInt::get(i64, -1), "lo");
  llvm::Value *loZero = builder.CreateICmpEQ(
      lo, llvm::ConstantInt::get(i64, 0), "lo.iszero");
  builder.CreateCondBr(loZero, bb372f, bb36f5);

  builder.SetInsertPoint(bb36f5);
  builder.CreateStore(llvm::ConstantInt::get(i64, 1), sink);
  builder.CreateBr(done);

  builder.SetInsertPoint(bb372f);
  llvm::Value *oldDestination =
      loadRegister(builder, rcx, "RCX", "RCX.entry");
  llvm::Value *hiZero = builder.CreateICmpEQ(
      hi, llvm::ConstantInt::get(i64, 0), "hi.iszero");
  llvm::Function *cttz = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::cttz, {i64});
  llvm::Value *index = builder.CreateCall(
      cttz, {hi, llvm::ConstantInt::getTrue(context)}, "cttz.index");
  llvm::Value *destination = builder.CreateSelect(
      hiZero, oldDestination, index, "bitscan.dst");
  builder.CreateStore(destination, sink);
  builder.CreateBr(done);

  builder.SetInsertPoint(done);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewritten = module.getFunction("bitscan_prime2_user");
  bool ok = expect(rewritten != nullptr, "prime2 bitscan user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(countSelectInsts(*rewritten) == 0,
               "prime2 bitscan zero-source select was not eliminated");
  ok &= expect(!hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rcx),
               "prime2 bitscan case kept RCX in may_use_entry");
  ok &= expect(hasCttzStoreToGlobal(*rewritten, sink),
               "prime2 bitscan result is not directly cttz");
  return ok && verifyOk(
                   module,
                   "module failed verifier after prime2 bitscan guard test");
}

// 正例 2：RDI != 0 直接支配守卫 select(RDI == 0, RCX, cttz(RDI))，
// select 必须消去且 @RCX 不再留下入口边界读。
bool testDominatedBitscanZeroGuardDirectDominance() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-bitscan-direct-dominance", context);
  attachTestAbiWithInputs(module, {"RDI", "RCX"});
  auto *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_direct_sink");
  auto *zeroSink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_direct_zero_sink");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "bitscan_direct_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *zeroBlock =
      llvm::BasicBlock::Create(context, "zero", function);
  llvm::BasicBlock *nonzeroBlock =
      llvm::BasicBlock::Create(context, "nonzero", function);
  llvm::BasicBlock *done =
      llvm::BasicBlock::Create(context, "done", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *argZero = builder.CreateICmpEQ(
      arg, llvm::ConstantInt::get(i64, 0), "arg.iszero");
  builder.CreateCondBr(argZero, zeroBlock, nonzeroBlock);

  builder.SetInsertPoint(zeroBlock);
  builder.CreateStore(llvm::ConstantInt::get(i64, 0), zeroSink);
  builder.CreateBr(done);

  builder.SetInsertPoint(nonzeroBlock);
  llvm::Value *oldDestination =
      loadRegister(builder, rcx, "RCX", "RCX.entry");
  llvm::Value *againZero = builder.CreateICmpEQ(
      arg, llvm::ConstantInt::get(i64, 0), "again.iszero");
  llvm::Function *cttz = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::cttz, {i64});
  llvm::Value *index = builder.CreateCall(
      cttz, {arg, llvm::ConstantInt::getTrue(context)}, "cttz.index");
  llvm::Value *destination = builder.CreateSelect(
      againZero, oldDestination, index, "bitscan.dst");
  builder.CreateStore(destination, sink);
  builder.CreateBr(done);

  builder.SetInsertPoint(done);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewritten = module.getFunction("bitscan_direct_user");
  bool ok = expect(rewritten != nullptr, "direct bitscan user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(countSelectInsts(*rewritten) == 0,
               "direct-dominance bitscan select was not eliminated");
  ok &= expect(!hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rcx),
               "direct-dominance bitscan case kept RCX in may_use_entry");
  ok &= expect(hasCttzStoreToGlobal(*rewritten, sink),
               "direct bitscan result is not directly cttz");
  return ok && verifyOk(
                   module,
                   "module failed verifier after direct-dominance bitscan test");
}

// 负例：汇聚块双前驱与条件不蕴含非零（RSI - 1 != 0 分支）都不得化简，
// select 与 @RCX 入口边界（may_use_entry）必须完整保留。
bool testDominatedBitscanZeroGuardNegativeCases() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-bitscan-negative", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RCX"});
  auto *i64 = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_negative_sink");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *cttz = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::cttz, {i64});

  // 负例 A：两条路径在 merge 汇聚；任一路径都不能把守卫条件变成常量。
  llvm::Function *convergent = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "bitscan_negative_convergent_user", module);
  llvm::BasicBlock *cEntry =
      llvm::BasicBlock::Create(context, "entry", convergent);
  llvm::BasicBlock *cLeft =
      llvm::BasicBlock::Create(context, "left", convergent);
  llvm::BasicBlock *cRight =
      llvm::BasicBlock::Create(context, "right", convergent);
  llvm::BasicBlock *cMerge =
      llvm::BasicBlock::Create(context, "merge", convergent);
  llvm::BasicBlock *cDone =
      llvm::BasicBlock::Create(context, "done", convergent);
  llvm::IRBuilder<> cBuilder(cEntry);
  llvm::Value *cRdi = loadRegister(cBuilder, rdi, "RDI", "c.rdi");
  llvm::Value *cRsi = loadRegister(cBuilder, rsi, "RSI", "c.rsi");
  llvm::Value *cRsiZero = cBuilder.CreateICmpEQ(
      cRsi, llvm::ConstantInt::get(i64, 0), "c.rsi.iszero");
  llvm::Value *cNeg = cBuilder.CreateSExt(cRsiZero, i64, "c.neg");
  llvm::Value *cHi = cBuilder.CreateAdd(cRdi, cNeg, "c.hi");
  llvm::Value *cBranch = cBuilder.CreateICmpEQ(
      cRdi, llvm::ConstantInt::get(i64, 0), "c.rdi.iszero");
  cBuilder.CreateCondBr(cBranch, cLeft, cRight);
  cBuilder.SetInsertPoint(cLeft);
  cBuilder.CreateStore(llvm::ConstantInt::get(i64, 0), sink);
  cBuilder.CreateBr(cMerge);
  cBuilder.SetInsertPoint(cRight);
  cBuilder.CreateStore(llvm::ConstantInt::get(i64, 1), sink);
  cBuilder.CreateBr(cMerge);
  cBuilder.SetInsertPoint(cMerge);
  llvm::Value *cOld = loadRegister(cBuilder, rcx, "RCX", "c.RCX.entry");
  llvm::Value *cHiZero = cBuilder.CreateICmpEQ(
      cHi, llvm::ConstantInt::get(i64, 0), "c.hi.iszero");
  llvm::Value *cIndex = cBuilder.CreateCall(
      cttz, {cHi, llvm::ConstantInt::getTrue(context)}, "c.cttz.index");
  llvm::Value *cDst =
      cBuilder.CreateSelect(cHiZero, cOld, cIndex, "c.bitscan.dst");
  cBuilder.CreateStore(cDst, sink);
  cBuilder.CreateBr(cDone);
  cBuilder.SetInsertPoint(cDone);
  cBuilder.CreateRetVoid();

  // 负例 B：分支只见证 RSI - 1 != 0，不能推出 hi 非零。
  llvm::Function *loNe = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "bitscan_negative_lo_ne_user", module);
  llvm::BasicBlock *lEntry =
      llvm::BasicBlock::Create(context, "entry", loNe);
  llvm::BasicBlock *lGuarded =
      llvm::BasicBlock::Create(context, "guarded", loNe);
  llvm::BasicBlock *lOther =
      llvm::BasicBlock::Create(context, "other", loNe);
  llvm::BasicBlock *lDone =
      llvm::BasicBlock::Create(context, "done", loNe);
  llvm::IRBuilder<> lBuilder(lEntry);
  llvm::Value *lRdi = loadRegister(lBuilder, rdi, "RDI", "l.rdi");
  llvm::Value *lRsi = loadRegister(lBuilder, rsi, "RSI", "l.rsi");
  llvm::Value *lLo = lBuilder.CreateAdd(
      lRsi, llvm::ConstantInt::get(i64, -1), "l.lo");
  llvm::Value *lLoNonZero = lBuilder.CreateICmpNE(
      lLo, llvm::ConstantInt::get(i64, 0), "l.lo.nonzero");
  lBuilder.CreateCondBr(lLoNonZero, lGuarded, lOther);
  lBuilder.SetInsertPoint(lOther);
  lBuilder.CreateStore(llvm::ConstantInt::get(i64, 0), sink);
  lBuilder.CreateBr(lDone);
  lBuilder.SetInsertPoint(lGuarded);
  llvm::Value *lOld = loadRegister(lBuilder, rcx, "RCX", "l.RCX.entry");
  llvm::Value *lRsiZero = lBuilder.CreateICmpEQ(
      lRsi, llvm::ConstantInt::get(i64, 0), "l.rsi.iszero");
  llvm::Value *lNeg = lBuilder.CreateSExt(lRsiZero, i64, "l.neg");
  llvm::Value *lHi = lBuilder.CreateAdd(lRdi, lNeg, "l.hi");
  llvm::Value *lHiZero = lBuilder.CreateICmpEQ(
      lHi, llvm::ConstantInt::get(i64, 0), "l.hi.iszero");
  llvm::Value *lIndex = lBuilder.CreateCall(
      cttz, {lHi, llvm::ConstantInt::getTrue(context)}, "l.cttz.index");
  llvm::Value *lDst =
      lBuilder.CreateSelect(lHiZero, lOld, lIndex, "l.bitscan.dst");
  lBuilder.CreateStore(lDst, sink);
  lBuilder.CreateBr(lDone);
  lBuilder.SetInsertPoint(lDone);
  lBuilder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  bool ok = true;
  for (llvm::StringRef functionName :
       {"bitscan_negative_convergent_user", "bitscan_negative_lo_ne_user"}) {
    llvm::Function *rewritten = module.getFunction(functionName);
    ok &= expect(rewritten != nullptr,
                 "negative bitscan user function missing");
    if (rewritten == nullptr) {
      continue;
    }
    ok &= expect(countSelectInsts(*rewritten) == 1,
                 "negative bitscan case incorrectly eliminated select");
    ok &= expect(hasBoundaryForUnit(
                     *rewritten,
                     notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rcx),
                 "negative bitscan case lost RCX may_use_entry boundary");
  }
  return ok && verifyOk(
                   module, "module failed verifier after negative bitscan test");
}

// 轻量正例：守卫 select 的 icmp 同时被 zext 写入全局/栈使用时，只替换
// select，icmp 本身及其它使用者必须完整保留。
bool testDominatedBitscanZeroGuardKeepsSharedCmpUses() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-bitscan-shared-cmp", context);
  attachTestAbiWithInputs(module, {"RDI", "RCX"});
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i8 = llvm::Type::getInt8Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_shared_sink");
  auto *zeroSink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_shared_zero_sink");
  auto *flagSink = new llvm::GlobalVariable(
      module, i8, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_shared_flag_sink");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "bitscan_shared_cmp_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *zeroBlock =
      llvm::BasicBlock::Create(context, "zero", function);
  llvm::BasicBlock *nonzeroBlock =
      llvm::BasicBlock::Create(context, "nonzero", function);
  llvm::BasicBlock *done =
      llvm::BasicBlock::Create(context, "done", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
  llvm::Value *argZero = builder.CreateICmpEQ(
      arg, llvm::ConstantInt::get(i64, 0), "shared.iszero");
  llvm::Value *flag =
      builder.CreateZExt(argZero, i8, "shared.cmp.zext");
  builder.CreateStore(flag, flagSink);
  builder.CreateCondBr(argZero, zeroBlock, nonzeroBlock);

  builder.SetInsertPoint(zeroBlock);
  builder.CreateStore(llvm::ConstantInt::get(i64, 0), zeroSink);
  builder.CreateBr(done);

  builder.SetInsertPoint(nonzeroBlock);
  llvm::Value *oldDestination =
      loadRegister(builder, rcx, "RCX", "RCX.entry");
  llvm::Function *cttz = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::cttz, {i64});
  llvm::Value *index = builder.CreateCall(
      cttz, {arg, llvm::ConstantInt::getTrue(context)}, "cttz.index");
  llvm::Value *destination = builder.CreateSelect(
      argZero, oldDestination, index, "bitscan.shared.dst");
  builder.CreateStore(destination, sink);
  builder.CreateBr(done);

  builder.SetInsertPoint(done);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewritten = module.getFunction("bitscan_shared_cmp_user");
  bool ok = expect(rewritten != nullptr, "shared-cmp bitscan user missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::ICmpInst *sharedCmp = nullptr;
  llvm::ZExtInst *sharedZext = nullptr;
  bool zextStored = false;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst);
        cmp != nullptr && cmp->getName() == "shared.iszero") {
      sharedCmp = cmp;
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(&inst);
        zext != nullptr && zext->getName() == "shared.cmp.zext") {
      sharedZext = zext;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        store != nullptr &&
        store->getPointerOperand()->stripPointerCasts() == flagSink &&
        llvm::isa<llvm::ZExtInst>(store->getValueOperand())) {
      zextStored = true;
    }
  }
  ok &= expect(countSelectInsts(*rewritten) == 0,
               "shared-cmp bitscan select was not eliminated");
  ok &= expect(sharedCmp != nullptr,
               "shared-cmp bitscan case erased the condition icmp");
  ok &= expect(sharedZext != nullptr && sharedCmp != nullptr &&
                   sharedZext->getOperand(0) == sharedCmp,
               "shared-cmp bitscan case broke the zext cmp user");
  ok &= expect(sharedCmp != nullptr && sharedCmp->getNumUses() >= 2,
               "shared-cmp bitscan case lost other cmp users");
  ok &= expect(zextStored,
               "shared-cmp bitscan case lost the stored zext user");
  ok &= expect(hasCttzStoreToGlobal(*rewritten, sink),
               "shared-cmp bitscan result is not directly cttz");
  return ok && verifyOk(
                   module,
                   "module failed verifier after shared-cmp bitscan test");
}

// 轻量负例：循环头（entry + latch 回边，双前驱）的分支条件不得泄漏到
// 循环体内（双前驱 body）的 select；select 必须保留。
bool testDominatedBitscanZeroGuardLoopHeaderNoLeak() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-bitscan-loop-header", context);
  attachTestAbiWithInputs(module, {"RDI", "RCX"});
  auto *i64 = llvm::Type::getInt64Ty(context);
  auto *i1 = llvm::Type::getInt1Ty(context);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_loop_sink");
  auto *dispatchCond = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_loop_dispatch_cond");
  auto *latchCond = new llvm::GlobalVariable(
      module, i1, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "bitscan_loop_latch_cond");
  auto *functionType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "bitscan_loop_header_user", module);
  llvm::Function *cttz = llvm::Intrinsic::getOrInsertDeclaration(
      &module, llvm::Intrinsic::cttz, {i64});
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *header =
      llvm::BasicBlock::Create(context, "header", function);
  llvm::BasicBlock *body =
      llvm::BasicBlock::Create(context, "body", function);
  llvm::BasicBlock *dispatch =
      llvm::BasicBlock::Create(context, "dispatch", function);
  llvm::BasicBlock *latch =
      llvm::BasicBlock::Create(context, "latch", function);
  llvm::BasicBlock *exitBlock =
      llvm::BasicBlock::Create(context, "exit", function);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *arg = loadRegister(builder, rdi, "RDI", "loop.rdi");
  builder.CreateBr(header);

  builder.SetInsertPoint(header);
  llvm::PHINode *loopValue =
      builder.CreatePHI(i64, 2, "loop.value");
  loopValue->addIncoming(arg, entry);
  llvm::Value *headerCmp = builder.CreateICmpEQ(
      loopValue, llvm::ConstantInt::get(i64, 0), "loop.header.iszero");
  builder.CreateCondBr(headerCmp, body, dispatch);

  builder.SetInsertPoint(body);
  llvm::Value *oldDestination =
      loadRegister(builder, rcx, "RCX", "loop.RCX.entry");
  llvm::Value *index = builder.CreateCall(
      cttz, {loopValue, llvm::ConstantInt::getTrue(context)},
      "loop.cttz.index");
  llvm::Value *destination = builder.CreateSelect(
      headerCmp, oldDestination, index, "loop.bitscan.dst");
  builder.CreateStore(destination, sink);
  llvm::Value *bodyNext =
      builder.CreateAdd(loopValue, llvm::ConstantInt::get(i64, 1),
                        "loop.body.next");
  builder.CreateBr(latch);

  builder.SetInsertPoint(dispatch);
  llvm::Value *dispatchFlag =
      builder.CreateLoad(i1, dispatchCond, "loop.dispatch.cond");
  builder.CreateCondBr(dispatchFlag, latch, exitBlock);

  builder.SetInsertPoint(latch);
  llvm::PHINode *latchValue =
      builder.CreatePHI(i64, 2, "loop.latch.value");
  latchValue->addIncoming(bodyNext, body);
  latchValue->addIncoming(loopValue, dispatch);
  loopValue->addIncoming(latchValue, latch);
  llvm::Value *latchFlag =
      builder.CreateLoad(i1, latchCond, "loop.latch.cond");
  builder.CreateCondBr(latchFlag, header, body);

  builder.SetInsertPoint(exitBlock);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewritten = module.getFunction("bitscan_loop_header_user");
  bool ok = expect(rewritten != nullptr, "loop-header bitscan user missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(countSelectInsts(*rewritten) == 1,
               "loop-header branch condition leaked into loop select");
  ok &= expect(hasBoundaryForUnit(
                   *rewritten,
                   notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rcx),
               "loop-header bitscan case lost RCX may_use_entry boundary");
  return ok && verifyOk(
                   module,
                   "module failed verifier after loop-header bitscan test");
}

bool localSsaMaskEquals(const llvm::APInt &mask, uint64_t expected) {
  if (mask.getBitWidth() == 0) {
    return expected == 0;
  }
  if (mask.getBitWidth() < 64) {
    uint64_t limit = (uint64_t(1) << mask.getBitWidth()) - 1;
    return (mask.getZExtValue() & limit) == (expected & limit);
  }
  if (mask.getBitWidth() == 64) {
    return mask.getZExtValue() == expected;
  }
  return false;
}

const notdec::bin2llvm::FunctionSummaryFacts *localSsaFunctionFacts(
    const std::map<llvm::Function *,
                   notdec::bin2llvm::FunctionSummaryFacts> &facts,
    llvm::StringRef name) {
  for (const auto &[function, entry] : facts) {
    if (function != nullptr && function->getName() == name) {
      return &entry;
    }
  }
  return nullptr;
}

bool expectLocalSsaRegister(
    const std::map<llvm::Function *,
                   notdec::bin2llvm::FunctionSummaryFacts> &facts,
    llvm::StringRef functionName, llvm::StringRef registerName,
    uint64_t expectedDef, uint64_t expectedEntry, uint64_t expectedUse,
    const char *label) {
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, functionName);
  std::string prefix =
      std::string(label) + " " + functionName.str() + " " + registerName.str();
  if (!expect(functionFacts != nullptr, (prefix + " facts missing").c_str())) {
    return false;
  }
  auto regIt = functionFacts->Registers.find(registerName.str());
  if (!expect(regIt != functionFacts->Registers.end(),
              (prefix + " register facts missing").c_str())) {
    return false;
  }
  const notdec::bin2llvm::SummaryRegisterFact &reg = regIt->second;
  bool ok = true;
  ok &= expect(localSsaMaskEquals(reg.MayBeDefinedMask, expectedDef),
               (prefix + " MayBeDefined mismatch").c_str());
  ok &= expect(localSsaMaskEquals(reg.MayBeEntryMask, expectedEntry),
               (prefix + " MayBeEntry mismatch").c_str());
  ok &= expect(localSsaMaskEquals(reg.MayUseEntryMask, expectedUse),
               (prefix + " MayUseEntry mismatch").c_str());
  return ok;
}

bool localSsaMetadataHasRegister(llvm::Function &function,
                                 llvm::StringRef metadataName,
                                 llvm::StringRef registerName) {
  llvm::MDNode *metadata = function.getMetadata(metadataName);
  if (metadata == nullptr) {
    return false;
  }
  std::string wanted = ("name=" + registerName).str();
  for (const llvm::MDOperand &operand : metadata->operands()) {
    auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
    if (node == nullptr || node->getNumOperands() != 1) {
      continue;
    }
    auto *text =
        llvm::dyn_cast_or_null<llvm::MDString>(node->getOperand(0).get());
    if (text != nullptr && text->getString() == wanted) {
      return true;
    }
  }
  return false;
}

bool localSsaSummaryHasField(llvm::Function &function,
                             llvm::StringRef registerName,
                             llvm::StringRef field) {
  llvm::MDNode *metadata = function.getMetadata("notdec.register.summary");
  if (metadata == nullptr) {
    return false;
  }
  std::string wanted = ("name=" + registerName).str();
  for (const llvm::MDOperand &operand : metadata->operands()) {
    auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
    if (node == nullptr) {
      continue;
    }
    bool nameMatch = false;
    bool fieldMatch = false;
    for (const llvm::MDOperand &sub : node->operands()) {
      auto *text = llvm::dyn_cast_or_null<llvm::MDString>(sub.get());
      if (text == nullptr) {
        continue;
      }
      if (text->getString() == wanted) {
        nameMatch = true;
      }
      if (text->getString() == field) {
        fieldMatch = true;
      }
    }
    if (nameMatch && fieldMatch) {
      return true;
    }
  }
  return false;
}

bool testLocalSsaEffectSummaryBasicDefAndPassthrough() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-basic", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");

  llvm::Function *passThrough = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "effect_passthrough_rdi", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", passThrough));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, entryRdi, "RDI.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *defineRax = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "effect_define_rax",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", defineRax));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *loadedRbx =
        loadRegister(builder, rbx, "RBX", "rbx.direct.read");
    llvm::Value *sum =
        builder.CreateAdd(entryRdi, loadedRbx, "define.rax");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, sum, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  ok &= expectLocalSsaRegister(facts, "effect_passthrough_rdi", "RDI", 0,
                               ~0ULL, 0, "passthrough");
  ok &= expectLocalSsaRegister(facts, "effect_passthrough_rdi", "RAX", 0,
                               ~0ULL, 0, "passthrough");
  ok &= expectLocalSsaRegister(facts, "effect_define_rax", "RDI", 0, ~0ULL,
                               ~0ULL, "define");
  ok &= expectLocalSsaRegister(facts, "effect_define_rax", "RAX", ~0ULL, 0, 0,
                               "define");
  ok &= expectLocalSsaRegister(facts, "effect_define_rax", "RBX", 0, ~0ULL,
                               ~0ULL, "define");
  const notdec::bin2llvm::FunctionSummaryFacts *passFacts =
      localSsaFunctionFacts(facts, "effect_passthrough_rdi");
  const notdec::bin2llvm::FunctionSummaryFacts *defineFacts =
      localSsaFunctionFacts(facts, "effect_define_rax");
  ok &= expect(passFacts != nullptr && defineFacts != nullptr,
               "basic effect summary function facts missing");
  if (passFacts != nullptr) {
    ok &= expect(!passFacts->NoReturn,
                 "passthrough function was marked noreturn");
  }
  if (defineFacts != nullptr) {
    ok &= expect(!defineFacts->NoReturn, "define function was marked noreturn");
  }

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewrittenPass = module.getFunction("effect_passthrough_rdi");
  llvm::Function *rewrittenDefine = module.getFunction("effect_define_rax");
  ok &= expect(rewrittenPass != nullptr && rewrittenDefine != nullptr,
               "basic effect summary rewritten functions missing");
  if (rewrittenPass != nullptr) {
    ok &= expect(!localSsaMetadataHasRegister(
                     *rewrittenPass, "notdec.register.summary.may_use_entry",
                     "RDI"),
                 "passthrough RDI was reported as may_use_entry");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenPass, "notdec.register.summary.preserves",
                     "RDI"),
                 "passthrough RDI was not reported as preserved");
    ok &= expect(localSsaSummaryHasField(*rewrittenPass, "RDI",
                                         "may_be_entry=true"),
                 "passthrough RDI summary lost may_be_entry");
    ok &= expect(
        rewrittenPass->getMetadata("notdec.register.summary.noreturn") ==
            nullptr,
        "passthrough function got noreturn metadata");
  }
  if (rewrittenDefine != nullptr) {
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenDefine,
                     "notdec.register.summary.may_use_entry", "RDI"),
                 "define function RDI was not reported as may_use_entry");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenDefine,
                     "notdec.register.summary.may_use_entry", "RBX"),
                 "define function RBX direct read was not may_use_entry");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenDefine, "notdec.register.summary.modifies",
                     "RAX"),
                 "define function RAX was not reported as modified");
    ok &= expect(localSsaSummaryHasField(*rewrittenDefine, "RAX",
                                         "may_be_defined=true"),
                 "define function RAX summary lost may_be_defined");
  }
  return ok &&
         verifyOk(module, "module failed verifier after basic effect summary");
}

bool testLocalSsaEffectSummaryPartialWriteAndBranchMerge() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-partial-merge", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  llvm::Function *partial = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "effect_partial_write_rax", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", partial));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *low32 = builder.CreateTrunc(entryRdi, i32Type, "low32");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i32Type, 32, 0, low32, "RAX.low32.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *branchMerge = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "effect_branch_merge_phi", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", branchMerge);
    llvm::BasicBlock *left =
        llvm::BasicBlock::Create(context, "left", branchMerge);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(context, "right", branchMerge);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", branchMerge);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *condition = builder.CreateICmpNE(
        entryRdi, llvm::ConstantInt::get(i64Type, 0), "condition");
    builder.CreateCondBr(condition, left, right);

    builder.SetInsertPoint(left);
    llvm::Value *leftValue =
        builder.CreateAdd(entryRdi, llvm::ConstantInt::get(i64Type, 11),
                          "left.value");
    builder.CreateBr(merge);

    builder.SetInsertPoint(right);
    builder.CreateBr(merge);

    builder.SetInsertPoint(merge);
    llvm::PHINode *phi = builder.CreatePHI(i64Type, 2, "merged.value");
    phi->addIncoming(leftValue, left);
    phi->addIncoming(entryRdi, right);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, phi, "RDI.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, phi, "RAX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  ok &= expectLocalSsaRegister(facts, "effect_partial_write_rax", "RAX",
                               0xFFFFFFFFULL, 0xFFFFFFFF00000000ULL, 0,
                               "partial write");
  ok &= expectLocalSsaRegister(facts, "effect_partial_write_rax", "RDI", 0,
                               ~0ULL, 0xFFFFFFFFULL, "partial write");
  ok &= expectLocalSsaRegister(facts, "effect_branch_merge_phi", "RDI",
                               ~0ULL, ~0ULL, ~0ULL, "branch merge");
  ok &= expectLocalSsaRegister(facts, "effect_branch_merge_phi", "RAX",
                               ~0ULL, 0, 0, "branch merge");

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewrittenPartial =
      module.getFunction("effect_partial_write_rax");
  llvm::Function *rewrittenMerge =
      module.getFunction("effect_branch_merge_phi");
  ok &= expect(rewrittenPartial != nullptr && rewrittenMerge != nullptr,
               "partial/merge rewritten functions missing");
  if (rewrittenPartial != nullptr) {
    ok &= expect(
        localSsaSummaryHasField(*rewrittenPartial, "RAX",
                                "may_be_entry=true"),
        "partial write RAX summary lost high-half may_be_entry");
    ok &= expect(
        localSsaSummaryHasField(*rewrittenPartial, "RAX",
                                "may_be_defined=true"),
        "partial write RAX summary lost low-half may_be_defined");
    ok &= expect(!localSsaMetadataHasRegister(
                     *rewrittenPartial,
                     "notdec.register.summary.may_use_entry", "RAX"),
                 "partial write RAX was reported as may_use_entry");
  }
  if (rewrittenMerge != nullptr) {
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenMerge, "notdec.register.summary.may_use_entry",
                     "RDI"),
                 "branch merge RDI was not reported as may_use_entry");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenMerge, "notdec.register.summary.modifies",
                     "RAX"),
                 "branch merge RAX was not reported as modified");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after partial write/branch merge");
}

bool testLocalSsaEffectSummaryCalleeSavedFrameSaveRestoreNotEntryUse() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-callee-saved", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 160);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)rdi;
  auto *frameIndex = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "effect_frame_dynamic_index");
  llvm::FunctionCallee escapeFrame = module.getOrInsertFunction(
      "effect_escape_frame",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));

  llvm::Function *roundTrip = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "callee_saved_dynamic_escape", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", roundTrip));
    llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64Type, 64, 0, nullptr, "RBX.entry");
    llvm::AllocaInst *frame = builder.CreateAlloca(
        frameType, nullptr, "notdec_stack.native.saved");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(64)},
        "frame.save64");
    builder.CreateStore(entryRbx, slot);
    llvm::Value *dynamicIndex =
        builder.CreateLoad(i64Type, frameIndex, "frame.dynamic.index");
    llvm::Value *dynamicSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), dynamicIndex}, "frame.dynamic");
    builder.CreateCall(escapeFrame, {dynamicSlot});
    llvm::Value *reloaded =
        builder.CreateLoad(i64Type, slot, "frame.reload64");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rbx,
        i64Type, 64, 0, reloaded, "RBX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *storeOnly = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "callee_saved_store_only_high_offset", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", storeOnly));
    llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64Type, 64, 0, nullptr, "RBX.entry");
    llvm::AllocaInst *frame = builder.CreateAlloca(
        frameType, nullptr, "notdec_stack.native.forwarded");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(96)},
        "frame.save96");
    builder.CreateStore(entryRbx, slot);
    llvm::Value *dynamicIndex =
        builder.CreateLoad(i64Type, frameIndex, "frame.dynamic.index");
    llvm::Value *dynamicSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), dynamicIndex}, "frame.dynamic");
    builder.CreateCall(escapeFrame, {dynamicSlot});
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rbx,
        i64Type, 64, 0, entryRbx, "RBX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *exactEscape = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "callee_saved_exact_escaped_slot", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", exactEscape));
    llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64Type, 64, 0, nullptr, "RBX.entry");
    llvm::AllocaInst *frame = builder.CreateAlloca(
        frameType, nullptr, "notdec_stack.native.escaped");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(32)},
        "frame.save32");
    builder.CreateStore(entryRbx, slot);
    builder.CreateCall(escapeFrame, {slot});
    llvm::Value *reloaded =
        builder.CreateLoad(i64Type, slot, "frame.reload32");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rbx,
        i64Type, 64, 0, reloaded, "RBX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  ok &= expectLocalSsaRegister(facts, "callee_saved_dynamic_escape", "RBX", 0,
                               ~0ULL, 0, "callee-saved dynamic escape");
  ok &= expectLocalSsaRegister(facts, "callee_saved_store_only_high_offset",
                               "RBX", 0, ~0ULL, 0,
                               "callee-saved store-only high offset");
  ok &= expectLocalSsaRegister(facts, "callee_saved_exact_escaped_slot",
                               "RBX", ~0ULL, 0, ~0ULL,
                               "callee-saved exact escape");

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewrittenRoundTrip =
      module.getFunction("callee_saved_dynamic_escape");
  llvm::Function *rewrittenStoreOnly =
      module.getFunction("callee_saved_store_only_high_offset");
  llvm::Function *rewrittenExact =
      module.getFunction("callee_saved_exact_escaped_slot");
  ok &= expect(rewrittenRoundTrip != nullptr && rewrittenStoreOnly != nullptr &&
                   rewrittenExact != nullptr,
               "callee-saved rewritten functions missing");
  if (rewrittenRoundTrip != nullptr) {
    ok &= expect(!localSsaMetadataHasRegister(
                     *rewrittenRoundTrip,
                     "notdec.register.summary.may_use_entry", "RBX"),
                 "dynamic escape frame save slot made RBX may_use_entry");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenRoundTrip,
                     "notdec.register.summary.preserves", "RBX"),
                 "callee-saved round-trip RBX was not reported as preserved");
  }
  if (rewrittenStoreOnly != nullptr) {
    ok &= expect(!localSsaMetadataHasRegister(
                     *rewrittenStoreOnly,
                     "notdec.register.summary.may_use_entry", "RBX"),
                 "store-only frame save slot made RBX may_use_entry");
  }
  if (rewrittenExact != nullptr) {
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenExact,
                     "notdec.register.summary.may_use_entry", "RBX"),
                 "exact escaped frame slot did not report RBX may_use_entry");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenExact, "notdec.register.summary.modifies",
                     "RBX"),
                 "exact escaped frame slot did not report RBX modified");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after callee-saved frame test");
}

bool testLocalSsaEffectSummaryRecursiveSccAndTransitiveMayUseEntry() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-recursive-scc", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  auto emitRdiCall = [&](llvm::IRBuilder<> &builder, llvm::Function *callee,
                         llvm::Value *pre, uint64_t callsiteId,
                         llvm::StringRef suffix) {
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, pre, std::string(suffix) + ".call_in",
        callsiteId);
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, callsiteId);
    return notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdi,
        i64Type, 64, 0, pre, std::string(suffix) + ".call_out",
        callsiteId);
  };

  llvm::Function *leaf = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "scc_leaf_use", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", leaf));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "leaf.RDI.entry");
    llvm::Value *sum =
        builder.CreateAdd(entryRdi, llvm::ConstantInt::get(i64Type, 1),
                          "leaf.sum");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, sum, "leaf.RAX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *middle = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "scc_middle_call", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", middle));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "middle.RDI.entry");
    llvm::Value *post = emitRdiCall(builder, leaf, entryRdi, 1, "middle");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, post, "middle.RDI.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *top = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "scc_top_call", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", top));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "top.RDI.entry");
    llvm::Value *post = emitRdiCall(builder, middle, entryRdi, 1, "top");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, post, "top.RDI.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *mutualA = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mutual_a", module);
  llvm::Function *mutualB = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mutual_b", module);
  llvm::Function *mutualC = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "mutual_c", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", mutualA));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "a.RDI.entry");
    llvm::Value *sum =
        builder.CreateAdd(entryRdi, llvm::ConstantInt::get(i64Type, 5),
                          "a.base.use");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, sum, "a.RAX.exit");
    llvm::Value *post = emitRdiCall(builder, mutualB, entryRdi, 1, "a");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, post, "a.RDI.exit");
    builder.CreateRetVoid();
  }
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", mutualB));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "b.RDI.entry");
    llvm::Value *post = emitRdiCall(builder, mutualC, entryRdi, 1, "b");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, post, "b.RDI.exit");
    builder.CreateRetVoid();
  }
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", mutualC));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "c.RDI.entry");
    llvm::Value *post = emitRdiCall(builder, mutualA, entryRdi, 1, "c");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, post, "c.RDI.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *selfRecursive = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "self_recursive_use",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", selfRecursive));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "self.RDI.entry");
    llvm::Value *post =
        emitRdiCall(builder, selfRecursive, entryRdi, 1, "self");
    llvm::Value *sum =
        builder.CreateAdd(post, llvm::ConstantInt::get(i64Type, 3),
                          "self.sum");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, sum, "self.RAX.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, post, "self.RDI.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  for (llvm::StringRef name :
       {"scc_leaf_use", "scc_middle_call", "scc_top_call", "mutual_a",
        "mutual_b", "mutual_c", "self_recursive_use"}) {
    ok &= expectLocalSsaRegister(facts, name, "RDI", 0, ~0ULL, ~0ULL,
                                 "transitive/recursive may_use_entry");
  }
  ok &= expectLocalSsaRegister(facts, "scc_leaf_use", "RAX", ~0ULL, 0, 0,
                               "scc leaf");
  ok &= expectLocalSsaRegister(facts, "mutual_a", "RAX", ~0ULL, 0, 0,
                               "mutual base");
  ok &= expectLocalSsaRegister(facts, "self_recursive_use", "RAX", ~0ULL, 0,
                               0, "self recursive");

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  for (llvm::StringRef name :
       {"scc_leaf_use", "scc_middle_call", "scc_top_call", "mutual_a",
        "mutual_b", "mutual_c", "self_recursive_use"}) {
    llvm::Function *rewritten = module.getFunction(name);
    ok &= expect(rewritten != nullptr,
                 "recursive SCC rewritten function missing");
    if (rewritten != nullptr) {
      ok &= expect(localSsaMetadataHasRegister(
                       *rewritten, "notdec.register.summary.may_use_entry",
                       "RDI"),
                   "recursive SCC RDI was not reported as may_use_entry");
    }
  }
  return ok && verifyOk(module,
                        "module failed verifier after recursive SCC test");
}

bool testLocalSsaEffectSummaryExternalCallClobberAndNoReturn() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-external-noreturn", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "effect_unknown_external",
      module);

  llvm::Function *clobber = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "effect_external_clobber", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", clobber));
    llvm::Value *entryRax = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rax,
        i64Type, 64, 0, nullptr, "RAX.entry");
    llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64Type, 64, 0, nullptr, "RBX.entry");
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    llvm::CallInst *call = builder.CreateCall(external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postRax = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64Type, 64, 0, entryRax, "RAX.call_out", 1);
    llvm::Value *postRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rbx,
        i64Type, 64, 0, entryRbx, "RBX.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, postRax, "RAX.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rbx,
        i64Type, 64, 0, postRbx, "RBX.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *noReturn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "effect_no_return_wrapper",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", noReturn));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "no_return.RDI.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "no_return.RDI.call_in", 1);
    llvm::CallInst *call = builder.CreateCall(external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, entryRdi, "no_return.RAX.exit");
    builder.CreateUnreachable();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  ok &= expectLocalSsaRegister(facts, "effect_external_clobber", "RAX",
                               ~0ULL, 0, 0, "external clobber");
  ok &= expectLocalSsaRegister(facts, "effect_external_clobber", "RBX", 0,
                               ~0ULL, 0, "external unaffected");
  ok &= expectLocalSsaRegister(facts, "effect_external_clobber", "RDI", 0,
                               ~0ULL, ~0ULL, "external call_in use");
  ok &= expectLocalSsaRegister(facts, "effect_no_return_wrapper", "RAX", 0,
                               ~0ULL, 0, "no-return");
  ok &= expectLocalSsaRegister(facts, "effect_no_return_wrapper", "RBX", 0,
                               ~0ULL, 0, "no-return");
  ok &= expectLocalSsaRegister(facts, "effect_no_return_wrapper", "RDI", 0,
                               ~0ULL, ~0ULL, "no-return");
  const notdec::bin2llvm::FunctionSummaryFacts *clobberFacts =
      localSsaFunctionFacts(facts, "effect_external_clobber");
  const notdec::bin2llvm::FunctionSummaryFacts *noReturnFacts =
      localSsaFunctionFacts(facts, "effect_no_return_wrapper");
  ok &= expect(clobberFacts != nullptr && noReturnFacts != nullptr,
               "external/noreturn effect facts missing");
  if (clobberFacts != nullptr) {
    ok &= expect(!clobberFacts->NoReturn,
                 "external clobber function was marked noreturn");
  }
  if (noReturnFacts != nullptr) {
    ok &= expect(noReturnFacts->NoReturn,
                 "unreachable wrapper was not marked noreturn");
  }

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewrittenClobber =
      module.getFunction("effect_external_clobber");
  llvm::Function *rewrittenNoReturn =
      module.getFunction("effect_no_return_wrapper");
  ok &= expect(rewrittenClobber != nullptr && rewrittenNoReturn != nullptr,
               "external/noreturn rewritten functions missing");
  if (rewrittenClobber != nullptr) {
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenClobber,
                     "notdec.register.summary.may_use_entry", "RDI"),
                 "external call_in RDI was not reported as may_use_entry");
    ok &= expect(!localSsaMetadataHasRegister(
                     *rewrittenClobber,
                     "notdec.register.summary.may_use_entry", "RAX"),
                 "external-clobbered RAX was reported as may_use_entry");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenClobber, "notdec.register.summary.modifies",
                     "RAX"),
                 "external-clobbered RAX was not reported as modified");
    ok &= expect(localSsaMetadataHasRegister(
                     *rewrittenClobber, "notdec.register.summary.preserves",
                     "RBX"),
                 "external call RBX was not reported as preserved");
    ok &= expect(!rewrittenClobber->hasFnAttribute(llvm::Attribute::NoReturn),
                 "external clobber function got NoReturn attribute");
  }
  if (rewrittenNoReturn != nullptr) {
    ok &= expect(
        rewrittenNoReturn->hasFnAttribute(llvm::Attribute::NoReturn),
        "no-return wrapper did not get NoReturn attribute");
    ok &= expect(
        rewrittenNoReturn->getMetadata("notdec.register.summary.noreturn") !=
            nullptr,
        "no-return wrapper did not get noreturn metadata");
    ok &= expect(
        localSsaMetadataHasRegister(
            *rewrittenNoReturn,
            "notdec.register.summary.may_use_entry", "RDI"),
        "no-return wrapper RDI was not reported as may_use_entry");
    ok &= expect(
        !localSsaMetadataHasRegister(*rewrittenNoReturn,
                                     "notdec.register.summary.modifies",
                                     "RAX"),
        "no-return wrapper reported RAX as modified");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after external call/noreturn test");
}

notdec::bin2llvm::NativeRegisterCallInputSlot
makeTestEvidenceRegSlot(const std::string &name, unsigned offsetBits = 0,
                        unsigned sizeBits = 64, bool isFloat = false) {
  notdec::bin2llvm::NativeRegisterCallInputSlot slot;
  slot.Kind = notdec::bin2llvm::NativeRegisterCallInputSlotKind::Register;
  slot.UnitName = name;
  slot.OffsetBits = offsetBits;
  slot.SizeBits = sizeBits;
  slot.Float = isFloat;
  return slot;
}

const notdec::bin2llvm::NativeRegisterExternalCallsite *
findLocalSsaCallsiteEvidence(
    const std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite>
        &callsites,
    const llvm::CallBase *call) {
  for (const auto &callsite : callsites) {
    if (callsite.Call == call) {
      return &callsite;
    }
  }
  return nullptr;
}

const notdec::bin2llvm::NativeRegisterCallsiteSlotEvidence *
findLocalSsaSlotEvidence(
    const notdec::bin2llvm::NativeRegisterExternalCallsite &callsite,
    llvm::StringRef unitName) {
  for (const auto &slot : callsite.Slots) {
    if (slot.UnitName == unitName) {
      return &slot;
    }
  }
  return nullptr;
}

bool testQuickRegisterPreScanModRefAndRecursiveScc() {
  llvm::LLVMContext context;
  llvm::Module module("quick-prescan-modref-scc", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  (void)rsi;
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "quick_prescan_sink");
  auto *frameType = llvm::ArrayType::get(i8Type, 128);

  llvm::Function *leaf = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_prescan_leaf",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", leaf));
    llvm::AllocaInst *frame = builder.CreateAlloca(
        frameType, nullptr, "notdec_stack.native");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(16)},
        "frame.slot");
    llvm::Value *rdiValue = loadRegister(builder, rdi, "RDI", "leaf.rdi");
    llvm::Value *rbxValue = loadRegister(builder, rbx, "RBX", "leaf.rbx");
    builder.CreateStore(rbxValue, slot);
    storeRegister(builder, rax, rdiValue, "RAX");
    builder.CreateRetVoid();
  }

  llvm::Function *unknownExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "quick_unknown_ext",
      module);
  llvm::Function *knownExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "quick_known_ext",
      module);
  llvm::Function *unknownCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_unknown_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", unknownCaller));
    builder.CreateCall(unknownExternal);
    builder.CreateRetVoid();
  }
  llvm::Function *knownCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_known_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", knownCaller));
    builder.CreateCall(knownExternal);
    builder.CreateRetVoid();
  }

  llvm::Function *sccA = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_scc_a", module);
  llvm::Function *sccB = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_scc_b", module);
  llvm::Function *sccC = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_scc_c", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", sccA));
    builder.CreateCall(sccB);
    builder.CreateRetVoid();
  }
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", sccB));
    storeRegister(builder, rax, llvm::ConstantInt::get(i64Type, 5), "RAX");
    builder.CreateCall(sccC);
    builder.CreateRetVoid();
  }
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", sccC));
    llvm::Value *rdiValue = loadRegister(builder, rdi, "RDI", "scc.rdi");
    builder.CreateStore(rdiValue, sink);
    builder.CreateCall(sccA);
    builder.CreateRetVoid();
  }
  llvm::Function *sccCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_scc_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", sccCaller));
    builder.CreateCall(sccA);
    builder.CreateRetVoid();
  }
  llvm::Function *tailNoReturn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "quick_tail_noreturn",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", tailNoReturn));
    builder.CreateUnreachable();
  }

  notdec::bin2llvm::NativeExternalCallShapeMap externalShapes;
  notdec::bin2llvm::NativeExternalCallShape knownShape;
  knownShape.Inputs.push_back(makeTestEvidenceRegSlot("RSI"));
  externalShapes.emplace("quick_known_ext", std::move(knownShape));

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeQuickRegisterPreScan(
          module, units, abi, {}, externalShapes);

  bool ok = true;
  ok &= expectLocalSsaRegister(facts, "quick_prescan_leaf", "RDI", 0, ~0ULL,
                               ~0ULL, "quick leaf read");
  ok &= expectLocalSsaRegister(facts, "quick_prescan_leaf", "RAX", ~0ULL, ~0ULL,
                               0, "quick leaf write");
  ok &= expectLocalSsaRegister(facts, "quick_prescan_leaf", "RBX", 0, ~0ULL,
                               0, "quick leaf unaffected save");
  ok &= expectLocalSsaRegister(facts, "quick_unknown_caller", "RDI", ~0ULL,
                               ~0ULL, ~0ULL, "quick unknown external input");
  ok &= expectLocalSsaRegister(facts, "quick_unknown_caller", "RAX", ~0ULL,
                               ~0ULL, 0, "quick unknown external clobber");
  ok &= expectLocalSsaRegister(facts, "quick_unknown_caller", "RBX", 0, ~0ULL,
                               0, "quick unknown external unaffected");
  ok &= expectLocalSsaRegister(facts, "quick_known_caller", "RSI", ~0ULL,
                               ~0ULL, ~0ULL, "quick known external input");
  ok &= expectLocalSsaRegister(facts, "quick_known_caller", "RDI", ~0ULL,
                               ~0ULL, 0, "quick known external no RDI read");
  for (llvm::StringRef name :
       {"quick_scc_a", "quick_scc_b", "quick_scc_c", "quick_scc_caller"}) {
    ok &= expectLocalSsaRegister(facts, name, "RDI", 0, ~0ULL, ~0ULL,
                                 "quick scc ref");
    ok &= expectLocalSsaRegister(facts, name, "RAX", ~0ULL, ~0ULL, 0,
                                 "quick scc mod");
  }
  const notdec::bin2llvm::FunctionSummaryFacts *noReturnFacts =
      localSsaFunctionFacts(facts, "quick_tail_noreturn");
  const notdec::bin2llvm::FunctionSummaryFacts *leafFacts =
      localSsaFunctionFacts(facts, "quick_prescan_leaf");
  ok &= expect(noReturnFacts != nullptr && noReturnFacts->NoReturn,
               "quick prescan missed NoReturn function");
  ok &= expect(leafFacts != nullptr && !leafFacts->NoReturn,
               "quick prescan marked returning function NoReturn");
  return ok && verifyOk(module,
                        "module failed verifier after quick prescan test");
}

bool testLocalSsaExternalCallsiteEvidenceOriginClassification() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-evidence-origins", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *xmm0 = createRegisterGlobal(module, "XMM0");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "evidence_origin_sink");
  auto *floatSource = new llvm::GlobalVariable(
      module, doubleType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "evidence_origin_float_source");
  llvm::Function *extA = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "evidence_origin_ext_a",
      module);
  llvm::Function *extB = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "evidence_origin_ext_b",
      module);

  llvm::Function *originUser = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "evidence_origin_user",
      module);
  llvm::CallInst *call1 = nullptr;
  llvm::CallInst *call2 = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", originUser));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *rdiUsed =
        builder.CreateAdd(entryRdi, llvm::ConstantInt::get(i64Type, 1),
                          "rdi.entry.use");
    builder.CreateStore(rdiUsed, sink);

    // Call 1: forwarded RDI, local RSI, explicit copy RDX, float XMM0.
    llvm::Value *loadedFloat =
        builder.CreateLoad(doubleType, floatSource, "float.load");
    llvm::Value *floatValue =
        builder.CreateFAdd(loadedFloat, llvm::ConstantFP::get(doubleType, 1.0),
                           "float.arg");
    llvm::Value *floatBits =
        builder.CreateBitCast(floatValue, i64Type, "float.bits");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 42), "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, entryRsi, "RDX.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, xmm0,
        i64Type, 64, 0, floatBits, "XMM0.call_in", 1);
    call1 = builder.CreateCall(voidType, extA);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call1, 1);
    llvm::Value *postRax = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rax,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0), "RAX.call_out", 1);

    // Call 2: consumed local RDI, integer-packed XMM0, CallClobber RAX, missing
    // RSI (forwarded entry without call_in).
    llvm::Value *consumed = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 3), "consumed.local");
    builder.CreateStore(consumed, sink);
    llvm::Value *consumedAddress =
        llvm::ConstantExpr::getPtrToInt(sink, i64Type);
    (void)builder.CreateICmpNE(consumed, consumedAddress,
                               "consumed.address.cmp");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, xmm0,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 7), "XMM0.call_in", 2);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rax,
        i64Type, 64, 0, postRax, "RAX.call_in", 2);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, consumed, "RDI.call_in", 2);
    call2 = builder.CreateCall(voidType, extB);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call2, 2);
    builder.CreateRetVoid();
  }

  llvm::Function *untouchedUser = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "evidence_untouched_user",
      module);
  llvm::CallInst *untouchedCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", untouchedUser));
    untouchedCall = builder.CreateCall(voidType, extA);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RAX"));
  slots.push_back(makeTestEvidenceRegSlot("XMM0", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *first = findLocalSsaCallsiteEvidence(callsites, call1);
  const auto *second = findLocalSsaCallsiteEvidence(callsites, call2);
  const auto *untouched =
      findLocalSsaCallsiteEvidence(callsites, untouchedCall);
  ok &= expect(first != nullptr && second != nullptr && untouched != nullptr,
               "local SSA evidence callsites missing");
  if (first != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*first, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*first, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*first, "RDX");
    const auto *xmmSlot = findLocalSsaSlotEvidence(*first, "XMM0");
    ok &= expect(rdiSlot != nullptr && rdiSlot->Origin == Origin::ForwardedEntry &&
                     rdiSlot->ForwardedEntryLike && rdiSlot->CallerInput,
                 "forwarded caller entry slot misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::LocalDefinition &&
                     !rsiSlot->ExplicitCopy && !rsiSlot->ConsumedLocal,
                 "local constant slot misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ExplicitCopy && rdxSlot->ForwardedEntryLike,
                 "explicit copy slot misclassified");
    ok &= expect(xmmSlot != nullptr &&
                     xmmSlot->Origin == Origin::LocalDefinition,
                 "float local slot was not LocalDefinition");
  }
  if (second != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*second, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*second, "RSI");
    const auto *raxSlot = findLocalSsaSlotEvidence(*second, "RAX");
    const auto *xmmSlot = findLocalSsaSlotEvidence(*second, "XMM0");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::LocalDefinition &&
                     !rdiSlot->ExplicitCopy && rdiSlot->ConsumedLocal,
                 "consumed local slot misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     rsiSlot->ForwardedEntryLike,
                 "missing call_in slot was not ForwardedEntry");
    ok &= expect(raxSlot != nullptr && raxSlot->Origin == Origin::CallClobber,
                 "call_out slot was not CallClobber");
    ok &= expect(xmmSlot != nullptr && xmmSlot->Origin == Origin::Mixed,
                 "integer packed XMM slot was not Mixed");
  }
  if (untouched != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*untouched, "RSI");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     rsiSlot->ForwardedEntryLike && !rsiSlot->CallerInput,
                 "untouched entry slot was not ForwardedEntry/!CallerInput");
  }
  return ok &&
         verifyOk(module, "module failed verifier after evidence origin test");
}

bool testLocalSsaExternalCallsiteEvidenceDrivesInferExternalAndIndirect() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-evidence-infer", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  createRegisterGlobal(module, "RDX");
  auto *targetSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "local_ssa_indirect_target");
  llvm::Function *directExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "local_ssa_direct_ext",
      module);

  llvm::Function *directCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "local_ssa_direct_caller",
      module);
  llvm::CallInst *directCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", directCaller));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 7), "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 9), "RSI.call_in", 1);
    directCall = builder.CreateCall(voidType, directExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*directCall, 1);
    builder.CreateRetVoid();
  }

  llvm::Function *indirectCaller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "local_ssa_indirect_caller",
      module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", indirectCaller));
    llvm::Value *target =
        builder.CreateLoad(ptrType, targetSlot, "indirect.target");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 5), "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 6), "RSI.call_in", 1);
    indirectCall = builder.CreateCall(voidType, target);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = expect(callsites.size() == 2,
                   "local SSA evidence did not collect both callsites");
  const auto *directEvidence =
      findLocalSsaCallsiteEvidence(callsites, directCall);
  const auto *indirectEvidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(directEvidence != nullptr &&
                   directEvidence->Kind ==
                       notdec::bin2llvm::NativeRegisterExternalCallsiteKind::
                           UnknownExternal &&
                   !directEvidence->Indirect,
               "direct external evidence misclassified");
  ok &= expect(indirectEvidence != nullptr && indirectEvidence->Indirect &&
                   indirectEvidence->Kind ==
                       notdec::bin2llvm::NativeRegisterExternalCallsiteKind::
                           UnknownExternal &&
                   indirectEvidence->CalleeName == "<indirect>",
               "indirect evidence misclassified");

  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("local_ssa_direct_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 2 &&
                   !prototypeIt->second.VarArg,
               "inferExternalCallShapes did not infer fixed arity 2");
  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 2 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI",
               "inferIndirectCallInputs did not infer RDI,RSI");
  return ok && verifyOk(
                   module,
                   "module failed verifier after evidence inference test");
}

// 外部未知调用（类似 faccessat）：RDI 经 callee-saved 32 位零扩展显式恢复，
// 拆成 `RDI[0:32]=entry` + `RDI[32:32]=0` 两段 explicit_copy call_in；RSI 经
// callee-saved 64 位显式恢复，RDX=2、RCX=512。evidence 必须提升为
// LocalDefinition(ExplicitCopy+ForwardedEntryLike)，推断完整 4 参而非 0 参。
bool testLocalSsaEvidenceExplicitCopyZeroExtendExternalCall() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-evidence-zeroext-external", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "zeroext_external_faccessat_like", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "zeroext_external_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::CallInst *rdiLo = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i32Type, 32, 0, builder.CreateTrunc(entryRdi, i32Type, "rdi.lo32"),
        "RDI.call_in", 1);
    rdiLo->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));
    llvm::CallInst *rdiHi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i32Type, 32, 32, llvm::ConstantInt::get(i32Type, 0), "RDI.call_in", 1);
    rdiHi->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));
    llvm::CallInst *rsiRestore = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    rsiRestore->setMetadata("notdec.register.explicit_copy",
                            llvm::MDNode::get(context, {}));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 2), "RDX.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 512), "RCX.call_in", 1);
    call = builder.CreateCall(voidType, external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "zero-ext external callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::LocalDefinition &&
                     rdiSlot->ExplicitCopy && rdiSlot->ForwardedEntryLike,
                 "zero-extended RDI slot was not promoted to LocalDefinition");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::LocalDefinition &&
                     rsiSlot->ExplicitCopy && rsiSlot->ForwardedEntryLike,
                 "explicitly restored RSI slot was not promoted");
  }

  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("zeroext_external_faccessat_like");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 4 &&
                   !prototypeIt->second.VarArg,
               "zero-extended external call did not infer 4 fixed args");
  return ok && verifyOk(
                   module,
                   "module failed verifier after zero-ext external test");
}

// 间接调用（类似 careadlinkat）：RDI 经 32 位零扩展显式恢复 + RSI/RDX/RCX
// 本地值，!notdec.indirect_inputs 推理必须给出完整 4 参而非空列表。
bool testLocalSsaEvidenceExplicitCopyZeroExtendIndirectCall() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-evidence-zeroext-indirect", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *ptrType = llvm::PointerType::get(context, 0);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *targetSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "zeroext_indirect_target");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "zeroext_indirect_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *target =
        builder.CreateLoad(ptrType, targetSlot, "indirect.target");
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::CallInst *rdiLo = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i32Type, 32, 0, builder.CreateTrunc(entryRdi, i32Type, "rdi.lo32"),
        "RDI.call_in", 1);
    rdiLo->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));
    llvm::CallInst *rdiHi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i32Type, 32, 32, llvm::ConstantInt::get(i32Type, 0), "RDI.call_in", 1);
    rdiHi->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0x11), "RSI.call_in",
        1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0x22), "RDX.call_in",
        1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0x33), "RCX.call_in",
        1);
    call = builder.CreateCall(voidType, target);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "zero-ext indirect callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::LocalDefinition &&
                     rdiSlot->ExplicitCopy && rdiSlot->ForwardedEntryLike,
                 "zero-extended indirect RDI slot was not promoted");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(call);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX" &&
                   indirectIt->second[3].UnitName == "RCX",
               "zero-extended indirect call did not infer RDI,RSI,RDX,RCX");
  return ok && verifyOk(
                   module,
                   "module failed verifier after zero-ext indirect test");
}

// 负向护栏：Mixed 槽若值链含 call clobber（SawCallOut），或浮点槽没有
// float_write/浮点定义标记，都不能被提升为 LocalDefinition。
bool testLocalSsaEvidenceExplicitCopyZeroExtendGuards() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-evidence-zeroext-guards", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *xmm0 = createRegisterGlobal(module, "XMM0");
  llvm::Function *clobberExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "zeroext_guard_clobber_ext", module);
  llvm::Function *targetExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "zeroext_guard_target_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "zeroext_guard_caller", module);
  llvm::CallInst *targetCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *clobberedRdi =
        notdec::bin2llvm::createNativeRegisterBoundary(
            builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut,
            rdi, i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 0),
            "RDI.call_out", 1);
    llvm::CallInst *clobberCall = builder.CreateCall(voidType, clobberExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*clobberCall, 1);

    // RDI: 低位入口值 + 高位来自被外部调用 clobber 的 call_out。
    llvm::CallInst *rdiLo = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i32Type, 32, 0, builder.CreateTrunc(entryRdi, i32Type, "rdi.lo32"),
        "RDI.call_in", 2);
    rdiLo->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));
    llvm::CallInst *rdiHi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i32Type, 32, 32,
        builder.CreateTrunc(clobberedRdi, i32Type, "rdi.hi32"), "RDI.call_in",
        2);
    rdiHi->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));

    // XMM0: 两段整数显式拷贝填满 64 位槽，但没有 float_write 标记。
    llvm::CallInst *xmmLo = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, xmm0,
        i32Type, 32, 0, builder.CreateTrunc(entryRdi, i32Type, "xmm.lo32"),
        "XMM0.call_in", 2);
    xmmLo->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));
    llvm::CallInst *xmmHi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, xmm0,
        i32Type, 32, 32, llvm::ConstantInt::get(i32Type, 0), "XMM0.call_in",
        2);
    xmmHi->setMetadata("notdec.register.explicit_copy",
                       llvm::MDNode::get(context, {}));

    targetCall = builder.CreateCall(voidType, targetExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*targetCall, 2);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("XMM0", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, targetCall);
  ok &= expect(evidence != nullptr, "guard callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *xmmSlot = findLocalSsaSlotEvidence(*evidence, "XMM0");
    ok &= expect(rdiSlot != nullptr && rdiSlot->Origin == Origin::Mixed &&
                     !rdiSlot->ExplicitCopy,
                 "call-clobber Mixed RDI slot was wrongly promoted");
    ok &= expect(xmmSlot != nullptr && xmmSlot->Origin == Origin::Mixed &&
                     !xmmSlot->ExplicitCopy,
                 "float slot without float_write was wrongly promoted");
  }
  return ok &&
         verifyOk(module, "module failed verifier after zero-ext guard test");
}

// CPython 3 层 type-slot 派发：`*( *( *(RDI+8) + 80 ) + 0 )` 载入目标指针到
// RDX 后 `call rdx`，RSI 是未写透传入口值。目标指针被间接调用本身消费，
// RDX 槽必须标 ConsumedLocal；间接调用只推断 1 参 [RDI]，绝不拉出 RSI/RDX。
bool testIndirectCallTargetRegisterMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-indirect-target-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_type_slot_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    // *( *( *(RDI + 8) + 80 ) + 0 ): obj->ob_type -> tp_as_* -> slot->fn.
    llvm::Value *obTypeAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 8), "ob_type.addr");
    llvm::Value *obType = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(obTypeAddr, ptrType), "ob_type");
    llvm::Value *slotAddr = builder.CreateAdd(
        obType, llvm::ConstantInt::get(i64Type, 80), "tp_as.addr");
    llvm::Value *slot = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(slotAddr, ptrType), "tp_as.slot");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(slot, ptrType), "slot.fn");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, fn, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "indirect type-slot callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::ForwardedEntry &&
                     rdiSlot->ForwardedEntryLike && rdiSlot->CallerInput,
                 "type-slot RDI receiver evidence misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     rsiSlot->ForwardedEntryLike && !rsiSlot->CallerInput,
                 "untouched RSI slot misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "indirect call target RDX slot was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "type-slot indirect call did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after type-slot consumed test");
}

// 显式拷贝给间接调用目标的槽（`mov rdx, rax; call rdx`）同样必须标
// ConsumedLocal；但普通 ExplicitCopy 实参槽（`mov rsi, rdi; call rdx`）
// 不能被波及。
bool testIndirectCallExplicitCopyTargetMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-indirect-explicit-copy-target", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_explicit_copy_target_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRax = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rax,
        i64Type, 64, 0, nullptr, "RAX.entry");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    // 普通显式拷贝实参：RDI -> RSI（不是 call 目标）。
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRdi, "RSI.call_in", 1);
    // 显式拷贝出来的间接调用目标：RAX -> RDX，随后 call rdx。
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, entryRax, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(entryRax, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "explicit-copy target callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::LocalDefinition &&
                     rsiSlot->ExplicitCopy && !rsiSlot->ConsumedLocal,
                 "ordinary ExplicitCopy argument slot was wrongly consumed");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ExplicitCopy && rdxSlot->ConsumedLocal,
                 "ExplicitCopy indirect call target slot was not consumed");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after explicit-copy target test");
}

bool testPruneUnselectedLocalCallInsRemovesOnlyExtraSlots() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-prune-call-ins", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Function *ext1 = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "prune_ext1", module);
  llvm::Function *ext2 = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "prune_ext2", module);
  llvm::Function *ext3 = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "prune_ext3", module);
  llvm::Function *user = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "prune_user", module);
  llvm::CallInst *call1 = nullptr;
  llvm::CallInst *call2 = nullptr;
  llvm::CallInst *call3 = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", user));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 1), "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i32Type, 32, 0, llvm::ConstantInt::get(i32Type, 1),
        "RDI.low.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 2), "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 3), "RDX.call_in", 1);
    call1 = builder.CreateCall(voidType, ext1);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call1, 1);

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 4), "RDI.call_in", 2);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 5), "RSI.call_in", 2);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 6), "RDX.call_in", 2);
    call2 = builder.CreateCall(voidType, ext2);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call2, 2);

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 7), "RDI.call_in", 3);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 8), "RSI.call_in", 3);
    call3 = builder.CreateCall(voidType, ext3);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call3, 3);
    builder.CreateRetVoid();
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      selectedSlots;
  selectedSlots[call1] = {makeTestEvidenceRegSlot("RDI"),
                          makeTestEvidenceRegSlot("RSI")};
  selectedSlots[call2] = {makeTestEvidenceRegSlot("RDI")};
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t removed =
      notdec::bin2llvm::pruneUnselectedLocalCallIns(module, selectedSlots,
                                                    units);
  bool ok = expect(removed == 3,
                   "pruneUnselectedLocalCallIns removed wrong node count");
  std::map<std::pair<uint64_t, std::string>, unsigned> remaining;
  for (llvm::Instruction &inst : llvm::instructions(*user)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    auto info = notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (!info ||
        info->Kind != notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn) {
      continue;
    }
    uint64_t id = notdec::bin2llvm::getNativeRegisterCallsiteId(*call);
    remaining[{id, info->Global->getName().str()}]++;
  }
  ok &= expect(remaining[{1, "RDI"}] == 2 &&
                   remaining[{1, "RSI"}] == 1 &&
                   remaining[{1, "RDX"}] == 0,
               "call1 selected call_in slots were not preserved correctly");
  ok &= expect(remaining[{2, "RDI"}] == 1 &&
                   remaining[{2, "RSI"}] == 0 &&
                   remaining[{2, "RDX"}] == 0,
               "call2 selected call_in slots were not preserved correctly");
  ok &= expect(remaining[{3, "RDI"}] == 1 &&
                   remaining[{3, "RSI"}] == 1,
               "unselected callsite call_in nodes were modified");
  return ok &&
         verifyOk(module, "module failed verifier after prune call_in test");
}

void attachV7SingleEngineAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__v7_single_engine_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  for (llvm::StringRef name : {"RDI", "RSI", "RDX"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }
  for (llvm::StringRef name : {"XMM0", "XMM1"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 4;
    input.MaxSize = 8;
    input.MetaType = "float";
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "RAX";
  abi.Outputs.push_back(output);
  for (llvm::StringRef name : {"RAX", "XMM0", "XMM1"}) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name.str();
    abi.Effects.push_back(killed);
  }
  for (llvm::StringRef name : {"RBX", "RBP"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name.str();
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

bool v7SingleEngineHasRawRegisterAccess(llvm::Function &function,
                                        llvm::ArrayRef<llvm::StringRef> names) {
  for (llvm::StringRef name : names) {
    if (hasRegisterLoad(function, name) ||
        hasRegisterStore(function, name)) {
      return true;
    }
  }
  return false;
}

std::string v7IndirectInputsText(const llvm::CallBase *call) {
  if (call == nullptr) {
    return {};
  }
  llvm::MDNode *node = call->getMetadata("notdec.indirect_inputs");
  if (node == nullptr) {
    return {};
  }
  const std::string prefix = "inputs=";
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text != nullptr && text->getString().starts_with(prefix)) {
      return text->getString().drop_front(prefix.size()).str();
    }
  }
  return {};
}

bool v7InputsTextHasUnit(const std::string &text, llvm::StringRef unit) {
  return text.find(("R," + unit + ",").str()) != std::string::npos;
}

bool testV7SingleEngineEndToEndInternalAndExternalCalls() {
  llvm::LLVMContext context;
  llvm::Module module("v7-single-engine-e2e-internal-external", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *voidPtrType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {ptrType}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)rsi;
  (void)rdx;
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "v7_e2e_sink");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep", voidPtrType);

  llvm::Function *internalCallee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "v7_internal_add",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", internalCallee));
    llvm::Value *arg = loadRegister(builder, rdi, "RDI", "arg");
    llvm::Value *sum = builder.CreateAdd(
        arg, llvm::ConstantInt::get(i64Type, 1), "sum");
    storeRegister(builder, rax, sum, "RAX");
    builder.CreateRetVoid();
  }
  llvm::Function *unknownExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "v7_unknown_ext", module);
  llvm::Function *knownExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "v7_known_ext", module);

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "v7_main_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Type *frameType = llvm::ArrayType::get(i8Type, 64);
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    builder.CreateCall(keep, {frame});
    llvm::Value *rbxSlot = builder.CreateInBoundsGEP(
        i8Type, frame, llvm::ConstantInt::get(i64Type, 16), "rbx.slot");
    llvm::Value *entryRbx = loadRegister(builder, rbx, "RBX", "entry.rbx");
    builder.CreateStore(entryRbx, rbxSlot);

    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 41), "RDI");
    builder.CreateCall(internalCallee);
    llvm::Value *internalReturn =
        loadRegister(builder, rax, "RAX", "internal.ret");
    builder.CreateStore(internalReturn, sink);

    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 7), "RDI");
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 9), "RSI");
    builder.CreateCall(unknownExternal);

    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1234),
                  "RDI");
    builder.CreateCall(knownExternal);
    llvm::Value *knownReturn =
        loadRegister(builder, rax, "RAX", "known.ret");
    builder.CreateStore(knownReturn, sink);

    llvm::Value *reloaded =
        builder.CreateLoad(i64Type, rbxSlot, "rbx.reload");
    storeRegister(builder, rbx, reloaded, "RBX");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeExternalPrototype knownProto;
  knownProto.FixedArgs = 1;
  knownProto.TypedParams = {
      notdec::bin2llvm::NativeExternalPrototype::ValueType::PointerSized};
  knownProto.TypedReturn =
      notdec::bin2llvm::NativeExternalPrototype::ValueType::I64;
  knownProto.MaxReturnRegisters = 1;
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.ExternalPrototypes.emplace("v7_known_ext", knownProto);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);

  bool ok = true;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ok &= expect(function.getMetadata("notdec.register.summary") != nullptr,
                 "V7 single engine did not attach register summary metadata");
  }
  llvm::NamedMDNode *externalInputs =
      module.getNamedMetadata("notdec.external_inputs");
  ok &= expect(externalInputs != nullptr &&
                   externalInputs->getNumOperands() > 0,
               "V7 single engine did not attach external_inputs metadata");

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "V7 single engine rewrite left boundary nodes");

  llvm::Function *rewrittenInternal = module.getFunction("v7_internal_add");
  llvm::Function *rewrittenCaller = module.getFunction("v7_main_caller");
  llvm::Function *rewrittenUnknown = module.getFunction("v7_unknown_ext");
  llvm::Function *rewrittenKnown = module.getFunction("v7_known_ext");
  ok &= expect(rewrittenInternal != nullptr && rewrittenCaller != nullptr &&
                   rewrittenUnknown != nullptr &&
                   rewrittenKnown != nullptr,
               "V7 single engine rewritten functions are missing");
  if (!ok) {
    return false;
  }
  ok &= expect(rewrittenInternal->arg_size() == 1 &&
                   rewrittenInternal->getReturnType()->isIntegerTy(64),
               "V7 internal callee has wrong rewritten signature");
  ok &= expect(rewrittenCaller->arg_size() == 0,
               "V7 caller exposed a fake parameter");
  ok &= expect(rewrittenKnown->getFunctionType()->getNumParams() == 1 &&
                   rewrittenKnown->getReturnType()->isIntegerTy(64),
               "V7 known external has wrong rewritten signature");
  ok &= expect(rewrittenUnknown->getFunctionType()->getNumParams() == 2,
               "V7 unknown external did not get two inferred parameters");
  ok &= expect(!v7SingleEngineHasRawRegisterAccess(
                   *rewrittenCaller,
                   {"RDI", "RSI", "RDX", "RAX", "RBX"}),
               "V7 caller left a raw register load/store");
  ok &= expect(!v7SingleEngineHasRawRegisterAccess(
                   *rewrittenInternal, {"RDI", "RSI", "RDX", "RAX", "RBX"}),
               "V7 callee left a raw register load/store");
  for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (call->getCalledFunction() == rewrittenInternal) {
      ok &= expect(call->arg_size() == 1 &&
                       llvm::isa<llvm::ConstantInt>(call->getArgOperand(0)),
                   "V7 internal call argument was not rewritten");
    }
    if (call->getCalledFunction() == rewrittenUnknown) {
      ok &= expect(call->arg_size() == 2,
                   "V7 unknown external call argument count mismatch");
    }
    if (call->getCalledFunction() == rewrittenKnown) {
      ok &= expect(call->arg_size() == 1,
                   "V7 known external call argument count mismatch");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after V7 internal/external e2e test");
}

bool testV7SingleEngineEndToEndIndirectAndFloatArgs() {
  llvm::LLVMContext context;
  llvm::Module module("v7-single-engine-e2e-indirect-float", context);
  module.setDataLayout("e-p:64:64");
  attachV7SingleEngineAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *xmm0 = createRegisterGlobal(module, "XMM0");
  llvm::GlobalVariable *xmm1 = createRegisterGlobal(module, "XMM1");
  (void)rax;
  auto *targetGlobal = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "v7_indirect_target");
  llvm::Function *clobberExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "v7_clobber_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "v7_indirect_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *target =
        builder.CreateLoad(ptrType, targetGlobal, "indirect.target");
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1234),
                  "RDI");
    llvm::StoreInst *floatStore = storeRegister(
        builder, xmm0,
        llvm::ConstantInt::get(i64Type, 0x3ff0000000000000ULL), "XMM0");
    floatStore->setMetadata(
        "notdec.register.float_write",
        llvm::MDNode::get(context,
                          llvm::MDString::get(context, "1")));
    // Integer bits packed into a float register without a float write marker:
    // must not be selected as a double argument.
    storeRegister(builder, xmm1, llvm::ConstantInt::get(i64Type, 7), "XMM1");
    builder.CreateCall(voidType, target);

    builder.CreateCall(clobberExternal);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x5678),
                  "RDI");
    llvm::StoreInst *floatStore2 = storeRegister(
        builder, xmm0,
        llvm::ConstantInt::get(i64Type, 0x4000000000000000ULL), "XMM0");
    floatStore2->setMetadata(
        "notdec.register.float_write",
        llvm::MDNode::get(context,
                          llvm::MDString::get(context, "1")));
    builder.CreateCall(voidType, target);
    builder.CreateRetVoid();
  }
  (void)rsi;
  (void)rdx;

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  if (::getenv("NOTDEC_DEBUG_V7_SINGLE_ENGINE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }

  llvm::Function *rewrittenCaller = module.getFunction("v7_indirect_caller");
  bool ok = expect(rewrittenCaller != nullptr,
                   "V7 indirect caller is missing");
  if (!ok) {
    return false;
  }
  std::vector<llvm::CallBase *> indirectCalls;
  for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() == nullptr) {
      indirectCalls.push_back(call);
    }
  }
  ok &= expect(indirectCalls.size() == 2,
               "V7 indirect caller did not keep two indirect callsites");
  if (!ok) {
    return false;
  }
  for (llvm::CallBase *call : indirectCalls) {
    const std::string text = v7IndirectInputsText(call);
    ok &= expect(v7InputsTextHasUnit(text, "RDI") &&
                     v7InputsTextHasUnit(text, "XMM0"),
                 "V7 indirect_inputs missing local integer/float argument");
    ok &= expect(!v7InputsTextHasUnit(text, "RSI") &&
                     !v7InputsTextHasUnit(text, "RDX") &&
                     !v7InputsTextHasUnit(text, "XMM1"),
                 "V7 indirect_inputs pulled untouched/clobber/integer-packed slot");
    const uint64_t id = notdec::bin2llvm::getNativeRegisterCallsiteId(*call);
    std::set<std::string> callInRegisters;
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *node = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (node == nullptr) {
        continue;
      }
      std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
          notdec::bin2llvm::parseNativeRegisterBoundary(*node);
      if (info &&
          info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
          info->CallsiteId == id) {
        callInRegisters.insert(info->Global->getName().str());
      }
    }
    ok &= expect(callInRegisters ==
                     std::set<std::string>{"RDI", "XMM0"},
                 "V7 indirect call kept wrong call_in candidate set");
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  if (::getenv("NOTDEC_DEBUG_V7_SINGLE_ENGINE") != nullptr) {
    module.print(llvm::errs(), nullptr);
  }
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "V7 indirect rewrite left boundary nodes");
  rewrittenCaller = module.getFunction("v7_indirect_caller");
  ok &= expect(rewrittenCaller != nullptr,
               "V7 indirect caller disappeared after rewrite");
  if (rewrittenCaller != nullptr) {
    unsigned indirectCount = 0;
    for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || call->getCalledFunction() != nullptr) {
        continue;
      }
      ++indirectCount;
      ok &= expect(call->arg_size() == 2,
                   "V7 indirect call did not materialize two arguments");
      unsigned floatArgs = 0;
      unsigned intArgs = 0;
      for (llvm::Value *arg : call->args()) {
        floatArgs += arg->getType()->isDoubleTy() ? 1 : 0;
        intArgs += arg->getType()->isIntegerTy(64) ? 1 : 0;
      }
      ok &= expect(floatArgs == 1 && intArgs == 1,
                   "V7 indirect call argument types are wrong");
    }
    ok &= expect(indirectCount == 2,
                 "V7 indirect rewrite lost an indirect callsite");
    ok &= expect(!v7SingleEngineHasRawRegisterAccess(
                     *rewrittenCaller,
                     {"RDI", "RSI", "RDX", "RAX", "XMM0", "XMM1"}),
                 "V7 indirect caller left a raw register load/store");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after V7 indirect/float e2e test");
}

// LShr 拆分出来的高位 range 喂给 call_out/exit 时，不应把 ZMM0.entry 的
// 全部 512 位都记成 MayUseEntry。
bool testLocalSsaEffectSummaryLShrSplitNotEntryUse() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-lshr-split", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i512Type = llvm::IntegerType::get(context, 512);
  llvm::Type *i448Type = llvm::IntegerType::get(context, 448);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", i512Type, 0, 64);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "lshr_split_ext", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "lshr_split_high_range",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, zmm0,
        i512Type, 512, 0, nullptr, "ZMM0.entry");
    llvm::Value *shifted = builder.CreateLShr(
        entry, llvm::ConstantInt::get(i512Type, 64), "zmm0.shifted");
    llvm::Value *high = builder.CreateTrunc(shifted, i448Type, "zmm0.high");
    llvm::CallInst *call = builder.CreateCall(voidType, external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    (void)notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        i448Type, 448, 64, high, "ZMM0.high.call_out", 1);
    (void)notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
        i448Type, 448, 64, high, "ZMM0.high.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, "lshr_split_high_range");
  ok &= expect(functionFacts != nullptr, "LShr split facts missing");
  if (functionFacts != nullptr) {
    auto regIt = functionFacts->Registers.find("ZMM0");
    ok &= expect(regIt != functionFacts->Registers.end(),
                 "LShr split ZMM0 facts missing");
    if (regIt != functionFacts->Registers.end()) {
      ok &= expect(regIt->second.MayUseEntryMask.isZero() &&
                       !regIt->second.MayUseEntry,
                   "LShr split marked ZMM0 entry bits as MayUseEntry");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after LShr split test");
}

// notdec.register.native_frame.keep 只是生命周期锚点，不应让 offset 0 的
// callee-saved 保存槽被判逃逸。
bool testLocalSsaEffectSummaryNativeFrameKeepNotEscape() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-native-frame-keep", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::PointerType *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 128);
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rbp = createRegisterGlobal(module, "RBP");
  llvm::FunctionCallee keep = module.getOrInsertFunction(
      "notdec.register.native_frame.keep",
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {ptrType},
                              false));
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "native_frame_keep_saves",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entryRbx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbx,
        i64Type, 64, 0, nullptr, "RBX.entry");
    llvm::Value *entryRbp = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rbp,
        i64Type, 64, 0, nullptr, "RBP.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *slot0 = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(0)},
        "frame.save0");
    llvm::Value *slot8 = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "frame.save8");
    builder.CreateStore(entryRbx, slot0);
    builder.CreateStore(entryRbp, slot8);
    builder.CreateCall(keep, {frame});
    llvm::Value *reloadedRbx = builder.CreateLoad(i64Type, slot0, "rbx.reload");
    llvm::Value *reloadedRbp = builder.CreateLoad(i64Type, slot8, "rbp.reload");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rbx,
        i64Type, 64, 0, reloadedRbx, "RBX.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rbp,
        i64Type, 64, 0, reloadedRbp, "RBP.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, "native_frame_keep_saves");
  ok &= expect(functionFacts != nullptr, "native_frame.keep facts missing");
  for (llvm::StringRef name : {"RBX", "RBP"}) {
    if (functionFacts == nullptr) {
      break;
    }
    auto regIt = functionFacts->Registers.find(name.str());
    ok &= expect(regIt != functionFacts->Registers.end() &&
                     regIt->second.MayUseEntryMask.isZero() &&
                     !regIt->second.MayUseEntry,
                 "native_frame.keep caused callee-saved slot to escape");
  }
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewritten = module.getFunction("native_frame_keep_saves");
  ok &= expect(rewritten != nullptr,
               "native_frame.keep rewritten function missing");
  if (rewritten != nullptr) {
    ok &= expect(localSsaMetadataHasRegister(
                     *rewritten, "notdec.register.summary.preserves", "RBX") &&
                     localSsaMetadataHasRegister(
                         *rewritten, "notdec.register.summary.preserves",
                         "RBP"),
                 "native_frame.keep broke callee-saved preserve metadata");
  }
  return ok &&
         verifyOk(module, "module failed verifier after native_frame.keep test");
}

// 一个函数里的 float constant 写不能通过模块级 FloatWrittenValues 污染
// 另一个函数里的同名 integer constant 0。
bool testV7SingleEngineFloatConstantWriteDoesNotLeakAcrossFunctions() {
  llvm::LLVMContext context;
  llvm::Module module("v7-float-constant-no-leak", context);
  module.setDataLayout("e-p:64:64");
  attachV7SingleEngineAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *xmm0 = createRegisterGlobal(module, "XMM0");
  llvm::GlobalVariable *xmm1 = createRegisterGlobal(module, "XMM1");
  auto *targetGlobal = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "v7_float_leak_target");
  llvm::Function *floatWriter = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "v7_float_zero_writer",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", floatWriter));
    llvm::Value *target =
        builder.CreateLoad(ptrType, targetGlobal, "float.target");
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 1), "RDI");
    llvm::StoreInst *floatStore = storeRegister(
        builder, xmm0, llvm::ConstantInt::get(i64Type, 0), "XMM0");
    floatStore->setMetadata(
        "notdec.register.float_write",
        llvm::MDNode::get(context, llvm::MDString::get(context, "1")));
    builder.CreateCall(voidType, target);
    builder.CreateRetVoid();
  }
  llvm::Function *integerWriter = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "v7_integer_zero_writer",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", integerWriter));
    llvm::Value *target =
        builder.CreateLoad(ptrType, targetGlobal, "integer.target");
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 2), "RDI");
    storeRegister(builder, xmm1, llvm::ConstantInt::get(i64Type, 0), "XMM1");
    builder.CreateCall(voidType, target);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  llvm::Function *rewrittenFloat = module.getFunction("v7_float_zero_writer");
  llvm::Function *rewrittenInteger =
      module.getFunction("v7_integer_zero_writer");
  bool ok = expect(rewrittenFloat != nullptr && rewrittenInteger != nullptr,
                   "V7 float leak test functions missing");
  if (!ok) {
    return false;
  }
  auto indirectCallOf = [](llvm::Function &function) -> llvm::CallBase * {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && call->getCalledFunction() == nullptr) {
        return call;
      }
    }
    return nullptr;
  };
  llvm::CallBase *floatCall = indirectCallOf(*rewrittenFloat);
  llvm::CallBase *integerCall = indirectCallOf(*rewrittenInteger);
  ok &= expect(floatCall != nullptr && integerCall != nullptr,
               "V7 float leak indirect calls missing");
  if (ok) {
    const std::string floatText = v7IndirectInputsText(floatCall);
    const std::string integerText = v7IndirectInputsText(integerCall);
    ok &= expect(v7InputsTextHasUnit(floatText, "RDI") &&
                     v7InputsTextHasUnit(floatText, "XMM0"),
                 "constant float write was not classified locally as float");
    ok &= expect(v7InputsTextHasUnit(integerText, "RDI") &&
                     !v7InputsTextHasUnit(integerText, "XMM1"),
                 "float constant leaked into integer constant callsite");
  }
  return ok &&
         verifyOk(module, "module failed verifier after float leak test");
}

// builder 之后 @RSP 读写已删除，只能靠 !notdec.callsite_sp_offset 恢复
// 第 7/8 个栈实参；跨单前驱块的 store 也要能找到。
bool testLocalSsaStackArgMetadataRecoveryAndCrossBlock() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-stack-meta-recovery", context);
  module.setDataLayout("e-p:64:64");
  attachX64StackTestAbi(module, 8);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "stack_meta_ext", module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "stack_meta_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", function);
  llvm::AllocaInst *frame = nullptr;
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    frame = builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *slot8 = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "arg8.slot");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 222), slot8);
    builder.CreateBr(callBlock);
    builder.SetInsertPoint(callBlock);
    llvm::Value *slot0 = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(0)},
        "arg7.slot");
    builder.CreateStore(llvm::ConstantInt::get(i64Type, 111), slot0);
    call = builder.CreateCall(voidType, external);
    llvm::Metadata *fields[] = {llvm::ConstantAsMetadata::get(
        llvm::ConstantInt::get(i64Type, 0))};
    call->setMetadata("notdec.callsite_sp_offset",
                      llvm::MDNode::get(context, fields));
    builder.CreateRetVoid();
  }

  auto makeStackSlot = [](uint64_t offset) {
    notdec::bin2llvm::NativeRegisterCallInputSlot slot;
    slot.Kind = notdec::bin2llvm::NativeRegisterCallInputSlotKind::Stack;
    slot.StackSpace = "stack";
    slot.StackOffset = offset;
    slot.StackSize = 8;
    slot.StackAlign = 8;
    return slot;
  };
  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeStackSlot(8));
  slots.push_back(makeStackSlot(16));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);
  bool ok = true;
  const notdec::bin2llvm::NativeRegisterExternalCallsite *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr, "stack metadata callsite evidence missing");
  if (evidence != nullptr) {
    ok &= expect(evidence->Slots.size() == 2,
                 "stack metadata callsite slot count mismatch");
    for (const auto &slot : evidence->Slots) {
      ok &= expect(
          slot.Kind == notdec::bin2llvm::NativeRegisterCallInputSlotKind::Stack &&
              slot.Origin ==
                  notdec::bin2llvm::NativeRegisterCallsiteValueOrigin::
                      LocalDefinition &&
              slot.StoreSizeBytes == 8,
          "stack argument 7/8 was not recovered from callsite_sp_offset");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after stack metadata test");
}

void attachTestAbiWithR12CalleeSaved(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__summary_ssa_r12_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "RDI";
  abi.Inputs.push_back(input);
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
  for (llvm::StringRef name : {"RBX", "RBP", "R12"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name.str();
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 32-bit 子段拆分的 callee-saved 恢复（load i64 + trunc/lshr 32 + 两条
// exit.i32）只把入口值写回 @R12，不应记成 MayUseEntry。
bool testLocalSsaEffectSummarySplit32RestoreNotEntryUse() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-split32-restore", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithR12CalleeSaved(module);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 128);
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "split32_callee_saved_restore", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entryR12 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12,
        i64Type, 64, 0, nullptr, "R12.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(16)},
        "frame.save16");
    builder.CreateStore(entryR12, slot);
    llvm::Value *loaded =
        builder.CreateLoad(i64Type, slot, "r12.reload");
    llvm::Value *lo = builder.CreateTrunc(loaded, i32Type, "r12.lo");
    llvm::Value *shifted = builder.CreateLShr(
        loaded, llvm::ConstantInt::get(i64Type, 32), "r12.hi.shift");
    llvm::Value *hi = builder.CreateTrunc(shifted, i32Type, "r12.hi");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r12,
        i32Type, 32, 0, lo, "R12.lo.exit");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r12,
        i32Type, 32, 32, hi, "R12.hi.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, "split32_callee_saved_restore");
  ok &= expect(functionFacts != nullptr, "split32 restore facts missing");
  if (functionFacts != nullptr) {
    auto regIt = functionFacts->Registers.find("R12");
    ok &= expect(regIt != functionFacts->Registers.end(),
                 "split32 restore R12 facts missing");
    if (regIt != functionFacts->Registers.end()) {
      ok &= expect(regIt->second.MayUseEntryMask.isZero() &&
                       !regIt->second.MayUseEntry,
                   "split32 restore marked R12 entry bits as MayUseEntry");
    }
  }
  return ok &&
         verifyOk(module, "module failed verifier after split32 restore test");
}

// mov rbx,rdi; call other_ext; mov rdi,rbx; call target_unknown_ext：
// 第二次调用前 @RDI 是显式拷贝写（值仍是 RDI.entry），必须保留为
// LocalDefinition(ExplicitCopy=true)，不能因 copy-prop 被误判成
// ForwardedEntry 而丢掉实参。
bool testV7SingleEngineExplicitCopyPreservesArgument() {
  llvm::LLVMContext context;
  llvm::Module module("v7-explicit-copy-arg", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI"});
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::Function *otherExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "v7_copy_other_ext",
      module);
  llvm::Function *targetExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "v7_copy_target_unknown_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "v7_explicit_copy_caller",
      module);
  llvm::CallInst *firstCall = nullptr;
  llvm::CallInst *secondCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *rdiValue = loadRegister(builder, rdi, "RDI", "rdi.entry");
    storeRegister(builder, rbx, rdiValue, "RBX");
    firstCall = builder.CreateCall(voidType, otherExt);
    llvm::Value *rbxValue = loadRegister(builder, rbx, "RBX", "rbx.copy");
    storeRegister(builder, rdi, rbxValue, "RDI");
    secondCall = builder.CreateCall(voidType, targetExt);
    builder.CreateRetVoid();
  }
  (void)firstCall;

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  bool ok = true;
  {
    llvm::Function *rewrittenCaller =
        module.getFunction("v7_explicit_copy_caller");
    ok &= expect(rewrittenCaller != nullptr,
                 "V7 explicit copy caller missing");
    if (rewrittenCaller != nullptr) {
      const uint64_t targetId =
          notdec::bin2llvm::getNativeRegisterCallsiteId(*secondCall);
      const uint64_t otherId =
          notdec::bin2llvm::getNativeRegisterCallsiteId(*firstCall);
      bool targetCallInHasExplicitCopy = false;
      bool otherCallInHasExplicitCopy = false;
      for (llvm::Instruction &inst : llvm::instructions(*rewrittenCaller)) {
        auto *node = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (node == nullptr) {
          continue;
        }
        std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
            notdec::bin2llvm::parseNativeRegisterBoundary(*node);
        if (!info ||
            info->Kind !=
                notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn ||
            info->Global != rdi) {
          continue;
        }
        if (info->CallsiteId == targetId &&
            node->getMetadata("notdec.register.explicit_copy") != nullptr) {
          targetCallInHasExplicitCopy = true;
        }
        if (info->CallsiteId == otherId &&
            node->getMetadata("notdec.register.explicit_copy") != nullptr) {
          otherCallInHasExplicitCopy = true;
        }
      }
      ok &= expect(targetCallInHasExplicitCopy,
                   "explicit copy RDI call_in lost explicit_copy metadata");
      ok &= expect(!otherCallInHasExplicitCopy,
                   "untouched RDI call_in was wrongly marked explicit_copy");
    }
  }

  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *rewrittenTarget =
      module.getFunction("v7_copy_target_unknown_ext");
  llvm::Function *rewrittenOther =
      module.getFunction("v7_copy_other_ext");
  ok &= expect(rewrittenTarget != nullptr && rewrittenOther != nullptr,
               "V7 explicit copy rewritten externals missing");
  if (rewrittenTarget != nullptr) {
    ok &= expect(rewrittenTarget->getFunctionType()->getNumParams() == 1 &&
                     rewrittenTarget->getFunctionType()->getParamType(0)
                         ->isIntegerTy(64),
                 "explicit-copy target_unknown_ext did not keep 1 i64 arg");
  }
  if (rewrittenOther != nullptr) {
    ok &= expect(rewrittenOther->getFunctionType()->getNumParams() == 0,
                 "untouched RDI call unexpectedly grew a parameter");
  }
  return ok &&
         verifyOk(module, "module failed verifier after explicit copy test");
}

// notdec.register.callsite_sp.* 与真实调用共享同一个 !notdec.callsite id，
// 且排在 call_in 之前。边界归属必须跳过它解析到真正的内部 callee，否则
// call_in/call_out 会被当成外部调用，caller 的 R12 被误标成 MayUseEntry。
bool testLocalSsaEffectSummarySkipsCallsiteSpOwner() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-callsite-sp-owner", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithR12CalleeSaved(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "callsite_sp_preserve_r12_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entryR12 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12,
        i64Type, 64, 0, nullptr, "callee.R12.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r12,
        i64Type, 64, 0, entryR12, "callee.R12.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "callsite_sp_owner_caller", module);
  llvm::CallInst *realCall = nullptr;
  {
    constexpr uint64_t callsiteId = 7;
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryR12 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12,
        i64Type, 64, 0, nullptr, "caller.R12.entry");
    notdec::bin2llvm::createNativeCallsiteSp(
        builder, llvm::ConstantInt::get(i64Type, 0), callsiteId);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r12,
        i64Type, 64, 0, entryR12, "caller.R12.call_in", callsiteId);
    realCall = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*realCall, callsiteId);
    llvm::Value *postR12 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r12,
        i64Type, 64, 0, entryR12, "caller.R12.call_out", callsiteId);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r12,
        i64Type, 64, 0, postR12, "caller.R12.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  ok &= expect(realCall != nullptr, "callsite_sp test real call missing");
  ok &= expectLocalSsaRegister(facts, "callsite_sp_preserve_r12_callee",
                               "R12", 0, ~0ULL, 0, "callsite_sp callee");
  ok &= expectLocalSsaRegister(facts, "callsite_sp_owner_caller", "R12", 0,
                               ~0ULL, 0, "callsite_sp caller");
  return ok && verifyOk(module,
                        "module failed verifier after callsite_sp owner test");
}

// 内部尾调用前从 notdec_stack.native 恢复 R12，并同时喂给 call_in 和
// call_out -> exit；callee 保留 R12（MayUseEntry == 0）时，caller 不应把
// 恢复出的 R12 记为 MayUseEntry / MayBeDefined。
bool testLocalSsaEffectSummaryTailCallRestoreNotEntryUse() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-tail-call-restore", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithR12CalleeSaved(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 128);
  llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");

  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "tail_call_preserve_r12_callee", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", callee));
    llvm::Value *entryR12 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12,
        i64Type, 64, 0, nullptr, "callee.R12.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r12,
        i64Type, 64, 0, entryR12, "callee.R12.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "tail_call_restore_r12_caller", module);
  {
    constexpr uint64_t callsiteId = 3;
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryR12 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12,
        i64Type, 64, 0, nullptr, "caller.R12.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(16)},
        "frame.save16");
    builder.CreateStore(entryR12, slot);
    llvm::Value *reloaded =
        builder.CreateLoad(i64Type, slot, "r12.reload");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, r12,
        i64Type, 64, 0, reloaded, "caller.R12.call_in", callsiteId);
    llvm::CallInst *realCall = builder.CreateCall(callee);
    realCall->setTailCall(true);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*realCall, callsiteId);
    llvm::Value *postR12 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r12,
        i64Type, 64, 0, reloaded, "caller.R12.call_out", callsiteId);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r12,
        i64Type, 64, 0, postR12, "caller.R12.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  ok &= expectLocalSsaRegister(facts, "tail_call_preserve_r12_callee", "R12",
                               0, ~0ULL, 0, "tail call callee");
  ok &= expectLocalSsaRegister(facts, "tail_call_restore_r12_caller", "R12",
                               0, ~0ULL, 0, "tail call restore caller");
  return ok && verifyOk(
                   module,
                   "module failed verifier after tail call restore test");
}

void attachTestAArch64SummaryAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__aarch64_summary_test";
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
  notdec::bin2llvm::NativeAbiParamEntry output;
  output.MinSize = 1;
  output.MaxSize = 8;
  output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  output.Storage.Name = "x0";
  abi.Outputs.push_back(output);
  for (unsigned index = 0; index < 8; ++index) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = "x" + std::to_string(index);
    abi.Effects.push_back(killed);
  }
  for (unsigned index = 19; index <= 30; ++index) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = "x" + std::to_string(index);
    abi.Effects.push_back(unaffected);
  }
  {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = "sp";
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// KnownVarArg 外部调用的候选尾参槽（open(path, 0) 的 RDX）没有被调用点
// 触碰时，Phase 1 必须把候选 call_in 裁掉，不能留成真实外部变参实参。
bool testV7SingleEngineKnownVarArgPrunesUntouchedTailSlot() {
  llvm::LLVMContext context;
  llvm::Module module("v7-known-vararg-prune-rdx", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Function *open = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "open", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "known_vararg_open_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1000),
                  "RDI");
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 0), "RSI");
    builder.CreateCall(voidType, open);
    builder.CreateRetVoid();
  }
  (void)rdx;

  notdec::bin2llvm::NativeExternalPrototype openProto;
  openProto.FixedArgs = 2;
  openProto.VarArg = true;
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.ExternalPrototypes.emplace("open", openProto);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);

  bool ok = true;
  caller = module.getFunction("known_vararg_open_caller");
  ok &= expect(caller != nullptr, "known vararg caller missing");
  if (caller == nullptr) {
    return false;
  }
  bool sawRdiCallIn = false;
  bool sawRsiCallIn = false;
  bool sawRdxCallIn = false;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (!info ||
        info->Kind !=
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn) {
      continue;
    }
    if (info->Global == rdi) {
      sawRdiCallIn = true;
    } else if (info->Global == rsi) {
      sawRsiCallIn = true;
    } else if (info->Global == rdx) {
      sawRdxCallIn = true;
    }
  }
  ok &= expect(sawRdiCallIn && sawRsiCallIn,
               "known vararg fixed call_in slots were lost");
  ok &= expect(!sawRdxCallIn,
               "untouched RDX vararg tail slot left a call_in node");

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary summary =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                          rewriteOptions);
  ok &= expect(summary.RemainingBoundaryNodes == 0,
               "known vararg rewrite left boundary nodes");
  caller = module.getFunction("known_vararg_open_caller");
  ok &= expect(caller != nullptr, "rewritten known vararg caller missing");
  if (caller != nullptr) {
    ok &= expect(countRegisterLoads(*caller, "RDI") == 0 &&
                     countRegisterLoads(*caller, "RSI") == 0 &&
                     countRegisterLoads(*caller, "RDX") == 0,
                 "known vararg caller left register reads after rewrite");
  }
  return ok && verifyOk(module,
                        "module failed verifier after known vararg prune test");
}

// 入口 @RDX 因另一分支的 32-bit partial write 产生 trunc/lshr range split，
// 但 open(path, 0) 所在主路径并未触碰 @RDX：range 拆分不能把 @RDX 误判为
// CallerInput，open 的候选尾参 call_in 必须被裁掉。
bool testV7SingleEngineRangeSplitUntouchedRdxNotCallerInput() {
  llvm::LLVMContext context;
  llvm::Module module("v7-range-split-untouched-rdx", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *conditionGlobal = new llvm::GlobalVariable(
      module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "range_split_condition");
  llvm::Function *open = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "open", module);
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdx->getType(), i32Type, 64, 32);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "range_split_open_caller", module);
  llvm::CallInst *openCall = nullptr;
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::BasicBlock *split =
        llvm::BasicBlock::Create(context, "split", caller);
    llvm::BasicBlock *cont =
        llvm::BasicBlock::Create(context, "cont", caller);
    llvm::IRBuilder<> builder(entry);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 0x1000),
                  "RDI");
    storeRegister(builder, rsi, llvm::ConstantInt::get(i64Type, 0), "RSI");
    openCall = builder.CreateCall(voidType, open);
    llvm::Value *condition =
        builder.CreateLoad(i1Type, conditionGlobal, "cond");
    builder.CreateCondBr(condition, split, cont);

    builder.SetInsertPoint(split);
    builder.CreateCall(partialWrite32,
                       {rdx, llvm::ConstantInt::get(i32Type, 1),
                        llvm::ConstantInt::get(i64Type, 32)});
    builder.CreateBr(cont);

    builder.SetInsertPoint(cont);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeExternalPrototype openProto;
  openProto.FixedArgs = 2;
  openProto.VarArg = true;
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.ExternalPrototypes.emplace("open", openProto);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);

  bool ok = true;
  caller = module.getFunction("range_split_open_caller");
  ok &= expect(caller != nullptr, "range split open caller missing");
  if (caller == nullptr) {
    return false;
  }
  bool sawRdiCallIn = false;
  bool sawRsiCallIn = false;
  bool sawRdxCallIn = false;
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (!info ||
        info->Kind !=
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn) {
      continue;
    }
    if (info->Global == rdi) {
      sawRdiCallIn = true;
    } else if (info->Global == rsi) {
      sawRsiCallIn = true;
    } else if (info->Global == rdx) {
      sawRdxCallIn = true;
    }
  }
  ok &= expect(sawRdiCallIn && sawRsiCallIn,
               "range split open fixed call_in slots were lost");
  ok &= expect(!sawRdxCallIn,
               "range split marked untouched RDX as caller input");

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                            rewriteOptions);
  caller = module.getFunction("range_split_open_caller");
  ok &= expect(caller != nullptr,
               "range split open caller missing after rewrite");
  if (caller != nullptr) {
    ok &= expect(countRegisterLoads(*caller, "RDX") == 0,
                 "range split open caller left RDX register reads");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after range split open test");
}

// 同一函数先后调用两个已知外部变参函数且都不传可选尾参：两处未剪枝的
// 候选 call_in(@x4..@x7, %x4.entry) 不能互相把候选 owner 数放大成
// CallerInput，尾槽必须全部裁掉。
bool testV7SingleEngineTwoVarArgCallsDoNotAmplifyUntouchedTail() {
  llvm::LLVMContext context;
  llvm::Module module("v7-two-vararg-untouched-tail", context);
  module.setDataLayout("e-p:64:64");
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__two_vararg_tail_test";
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
  {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 8;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = "x0";
    abi.Outputs.push_back(output);
  }
  for (unsigned index = 0; index < 3; ++index) {
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = "x" + std::to_string(index);
    abi.Effects.push_back(killed);
  }
  for (unsigned index = 3; index <= 30; ++index) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = "x" + std::to_string(index);
    abi.Effects.push_back(unaffected);
  }
  {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = "sp";
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  std::vector<llvm::GlobalVariable *> regs;
  for (unsigned index = 0; index < 8; ++index) {
    regs.push_back(createRegisterGlobal(module, "x" + std::to_string(index)));
  }
  llvm::Function *fprintfChk = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__fprintf_chk", module);
  llvm::Function *printfChk = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__printf_chk", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "two_vararg_untouched_tail_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    storeRegister(builder, regs[0], llvm::ConstantInt::get(i64Type, 0x1000),
                  "x0");
    storeRegister(builder, regs[1], llvm::ConstantInt::get(i64Type, 0), "x1");
    storeRegister(builder, regs[2], llvm::ConstantInt::get(i64Type, 0x2000),
                  "x2");
    builder.CreateCall(voidType, fprintfChk);
    storeRegister(builder, regs[0], llvm::ConstantInt::get(i64Type, 0), "x0");
    storeRegister(builder, regs[1], llvm::ConstantInt::get(i64Type, 0x3000),
                  "x1");
    builder.CreateCall(voidType, printfChk);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::NativeExternalPrototype fprintfProto;
  fprintfProto.FixedArgs = 3;
  fprintfProto.VarArg = true;
  notdec::bin2llvm::NativeExternalPrototype printfProto;
  printfProto.FixedArgs = 2;
  printfProto.VarArg = true;
  notdec::bin2llvm::NativeLocalRegisterSSAOptions localOptions;
  localOptions.ExternalPrototypes.emplace("__fprintf_chk", fprintfProto);
  localOptions.ExternalPrototypes.emplace("__printf_chk", printfProto);
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, localOptions);

  bool ok = true;
  caller = module.getFunction("two_vararg_untouched_tail_caller");
  ok &= expect(caller != nullptr, "two vararg caller missing");
  if (caller == nullptr) {
    return false;
  }
  for (llvm::Instruction &inst : llvm::instructions(*caller)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (!info ||
        info->Kind !=
            notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn) {
      continue;
    }
    for (unsigned index = 4; index < 8; ++index) {
      if (info->Global == regs[index]) {
        ok &= expect(false,
                     "two vararg calls amplified an untouched tail call_in");
      }
    }
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteOptions rewriteOptions;
  rewriteOptions.ExternalPrototypes = localOptions.ExternalPrototypes;
  (void)notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module,
                                                            rewriteOptions);
  caller = module.getFunction("two_vararg_untouched_tail_caller");
  ok &= expect(caller != nullptr, "two vararg caller missing after rewrite");
  if (caller != nullptr) {
    for (unsigned index = 4; index < 8; ++index) {
      ok &= expect(
          countRegisterLoads(*caller, "x" + std::to_string(index)) == 0,
          "two vararg calls left untouched tail register reads");
    }
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after two vararg tail test");
}

// AArch64 帧指针序言把 gep(frame+80) -> ptrtoint 喂给 call_in(@x29)；
// [frame+80] 是 x29 的 callee-saved 保存槽，不能被误判逃逸。
bool testLocalSsaEffectSummaryFramePointerPtrToIntCallInNotEscape() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-fp-ptrtoint-call-in", context);
  module.setDataLayout("e-p:64:64");
  attachTestAArch64SummaryAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 128);
  llvm::GlobalVariable *x29 = createRegisterGlobal(module, "x29");
  llvm::Function *callee = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "fp_prologue_target",
      module);
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "fp_prologue_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entryX29 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x29,
        i64Type, 64, 0, nullptr, "x29.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *saveSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(80)},
        "frame.save80");
    builder.CreateStore(entryX29, saveSlot);
    llvm::Value *framePtr = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(80)},
        "frame.fp");
    llvm::Value *framePtrInt =
        builder.CreatePtrToInt(framePtr, i64Type, "frame.fp.int");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, x29,
        i64Type, 64, 0, framePtrInt, "x29.call_in", 1);
    llvm::CallInst *call = builder.CreateCall(voidType, callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *reloaded =
        builder.CreateLoad(i64Type, saveSlot, "x29.reload");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, x29,
        i64Type, 64, 0, reloaded, "x29.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = expectLocalSsaRegister(facts, "fp_prologue_caller", "x29", 0,
                                   ~0ULL, 0, "frame pointer prologue");
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewritten = module.getFunction("fp_prologue_caller");
  ok &= expect(rewritten != nullptr, "rewritten fp prologue missing");
  if (rewritten != nullptr) {
    ok &= expect(localSsaMetadataHasRegister(
                     *rewritten, "notdec.register.summary.preserves", "x29"),
                 "frame pointer prologue broke x29 preserve metadata");
    ok &= expect(!localSsaMetadataHasRegister(
                     *rewritten,
                     "notdec.register.summary.may_use_entry", "x29"),
                 "frame pointer prologue marked x29 may_use_entry");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after frame pointer prologue test");
}

// select i1 %cond, i64 %x1.entry, i64 %x0.entry 写回 exit(@x0)：csel 是
// 有条件计算，两个数据臂都被真实观察，x0 必须登记 may_use_entry。
bool testLocalSsaEffectSummarySelectBothArmsUseEntry() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-select-both-arms", context);
  module.setDataLayout("e-p:64:64");
  attachTestAArch64SummaryAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *x0 = createRegisterGlobal(module, "x0");
  llvm::GlobalVariable *x1 = createRegisterGlobal(module, "x1");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "select_entry_x0", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entryX0 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x0,
        i64Type, 64, 0, nullptr, "x0.entry");
    llvm::Value *entryX1 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x1,
        i64Type, 64, 0, nullptr, "x1.entry");
    llvm::Value *condition = builder.CreateICmpNE(
        entryX1, llvm::ConstantInt::get(i64Type, 0), "cond");
    llvm::Value *selected =
        builder.CreateSelect(condition, entryX1, entryX0, "selected");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, x0,
        i64Type, 64, 0, selected, "x0.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = expectLocalSsaRegister(facts, "select_entry_x0", "x0", ~0ULL,
                                   ~0ULL, ~0ULL, "select both arms");
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewritten = module.getFunction("select_entry_x0");
  ok &= expect(rewritten != nullptr, "rewritten select entry missing");
  if (rewritten != nullptr) {
    ok &= expect(localSsaMetadataHasRegister(
                     *rewritten,
                     "notdec.register.summary.may_use_entry", "x0"),
                 "select data arm lost x0 may_use_entry metadata");
  }
  return ok &&
         verifyOk(module, "module failed verifier after select entry test");
}

// callee-saved 寄存器保存到非逃逸帧槽后，经拆位/phi/zext/shl/or disjoint
// 重组重存回同一帧槽再恢复到 exit：必须保持 preserves 且 may_use_entry=false。
bool testLocalSsaEffectSummaryDisjointOrFrameRestore() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-disjoint-or-restore", context);
  module.setDataLayout("e-p:64:64");
  attachTestAArch64SummaryAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 128);
  llvm::GlobalVariable *x27 = createRegisterGlobal(module, "x27");

  llvm::Function *frameFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "disjoint_or_frame_restore", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", frameFunction);
    llvm::BasicBlock *loop =
        llvm::BasicBlock::Create(context, "loop", frameFunction);
    llvm::BasicBlock *exitBlock =
        llvm::BasicBlock::Create(context, "exit", frameFunction);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *entryX27 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x27,
        i64Type, 64, 0, nullptr, "x27.entry");
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *slot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(16)},
        "frame.save16");
    builder.CreateStore(entryX27, slot);
    llvm::Value *entryLo = builder.CreateTrunc(entryX27, i32Type,
                                               "x27.entry.lo");
    llvm::Value *entryHiShift = builder.CreateLShr(
        entryX27, llvm::ConstantInt::get(i64Type, 32),
        "x27.entry.hi.shift");
    llvm::Value *entryHi =
        builder.CreateTrunc(entryHiShift, i32Type, "x27.entry.hi");
    builder.CreateBr(loop);

    builder.SetInsertPoint(loop);
    llvm::PHINode *loPhi =
        builder.CreatePHI(i32Type, 2, "x27.lo.phi");
    llvm::PHINode *hiPhi =
        builder.CreatePHI(i32Type, 2, "x27.hi.phi");
    llvm::Value *loaded =
        builder.CreateLoad(i64Type, slot, "x27.reload");
    llvm::Value *lo = builder.CreateTrunc(loaded, i32Type, "x27.lo");
    llvm::Value *hiShift = builder.CreateLShr(
        loaded, llvm::ConstantInt::get(i64Type, 32), "x27.hi.shift");
    llvm::Value *hi = builder.CreateTrunc(hiShift, i32Type, "x27.hi");
    loPhi->addIncoming(entryLo, entry);
    loPhi->addIncoming(lo, loop);
    hiPhi->addIncoming(entryHi, entry);
    hiPhi->addIncoming(hi, loop);
    llvm::Value *zextLo =
        builder.CreateZExt(loPhi, i64Type, "x27.lo.zext");
    llvm::Value *zextHi =
        builder.CreateZExt(hiPhi, i64Type, "x27.hi.zext");
    llvm::Value *shlHi = builder.CreateShl(
        zextHi, llvm::ConstantInt::get(i64Type, 32), "x27.hi.shl");
    llvm::Value *recombined =
        builder.CreateOr(shlHi, zextLo, "x27.recombine",
                         /*IsDisjoint=*/true);
    builder.CreateStore(recombined, slot);
    builder.CreateCondBr(llvm::ConstantInt::getFalse(context), loop,
                         exitBlock);

    builder.SetInsertPoint(exitBlock);
    llvm::Value *final = builder.CreateLoad(i64Type, slot, "x27.final");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, x27,
        i64Type, 64, 0, final, "x27.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *directFunction = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "disjoint_or_direct_restore", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", directFunction));
    llvm::Value *entryX27 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x27,
        i64Type, 64, 0, nullptr, "x27.direct.entry");
    llvm::Value *lo = builder.CreateTrunc(entryX27, i32Type,
                                          "x27.direct.lo");
    llvm::Value *hiShift = builder.CreateLShr(
        entryX27, llvm::ConstantInt::get(i64Type, 32),
        "x27.direct.hi.shift");
    llvm::Value *hi = builder.CreateTrunc(hiShift, i32Type,
                                          "x27.direct.hi");
    llvm::Value *zextLo =
        builder.CreateZExt(lo, i64Type, "x27.direct.lo.zext");
    llvm::Value *zextHi =
        builder.CreateZExt(hi, i64Type, "x27.direct.hi.zext");
    llvm::Value *shlHi = builder.CreateShl(
        zextHi, llvm::ConstantInt::get(i64Type, 32),
        "x27.direct.hi.shl");
    llvm::Value *recombined =
        builder.CreateOr(shlHi, zextLo, "x27.direct.recombine",
                         /*IsDisjoint=*/true);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, x27,
        i64Type, 64, 0, recombined, "x27.direct.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = expectLocalSsaRegister(facts, "disjoint_or_frame_restore", "x27",
                                   0, ~0ULL, 0, "disjoint or frame restore");
  ok &= expectLocalSsaRegister(facts, "disjoint_or_direct_restore", "x27", 0,
                               ~0ULL, 0, "disjoint or direct restore");
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  for (llvm::StringRef name :
       {"disjoint_or_frame_restore", "disjoint_or_direct_restore"}) {
    llvm::Function *rewritten = module.getFunction(name);
    ok &= expect(rewritten != nullptr,
                 "rewritten disjoint_or function missing");
    if (rewritten == nullptr) {
      continue;
    }
    ok &= expect(localSsaMetadataHasRegister(
                     *rewritten, "notdec.register.summary.preserves", "x27"),
                 "disjoint_or restore broke x27 preserve metadata");
    ok &= expect(!localSsaMetadataHasRegister(
                     *rewritten,
                     "notdec.register.summary.may_use_entry", "x27"),
                 "disjoint_or restore marked x27 may_use_entry");
  }
  return ok &&
         verifyOk(module, "module failed verifier after disjoint or test");
}

// 单层内部 noreturn：die() 内部调 @exit，caller 分支 A 改写 callee-saved
// 寄存器 RBX 后调用 die() 再坠入公共 ret，分支 B 正常恢复 RBX。若不在局部
// SSA 前截断分支 A，未恢复的常数会沿 phi 污染出口并破坏 RBX 的 preserves。
bool testDerivedInternalNoReturnSingleLayerTruncatesAndPreserves() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-derived-noreturn-single", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *exitType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i32Type}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  llvm::Function *exitFn = llvm::Function::Create(
      exitType, llvm::GlobalValue::ExternalLinkage, "exit", module);

  llvm::Function *die = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "derived_die", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", die));
    builder.CreateCall(exitFn, {llvm::ConstantInt::get(i32Type, 1)});
    builder.CreateRetVoid();
  }

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "derived_noreturn_caller",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", caller);
    llvm::BasicBlock *dead =
        llvm::BasicBlock::Create(context, "dead_branch", caller);
    llvm::BasicBlock *live =
        llvm::BasicBlock::Create(context, "live_branch", caller);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "common.ret", caller);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *saved = loadRegister(builder, rbx, "RBX", "rbx.saved");
    llvm::Value *cond = loadRegister(builder, rdi, "RDI", "cond");
    llvm::Value *nonzero =
        builder.CreateICmpNE(cond, llvm::ConstantInt::get(i64Type, 0),
                             "cond.nonzero");
    builder.CreateCondBr(nonzero, dead, live);

    builder.SetInsertPoint(dead);
    storeRegister(builder, rbx, llvm::ConstantInt::get(i64Type, 42), "RBX");
    builder.CreateCall(die);
    builder.CreateBr(merge);

    builder.SetInsertPoint(live);
    storeRegister(builder, rbx, saved, "RBX");
    builder.CreateBr(merge);

    builder.SetInsertPoint(merge);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  die = module.getFunction("derived_die");
  caller = module.getFunction("derived_noreturn_caller");
  bool ok = expect(die != nullptr && caller != nullptr,
                   "derived noreturn single-layer functions missing");
  if (!ok) {
    return false;
  }
  ok &= expect(die->hasFnAttribute(llvm::Attribute::NoReturn),
               "derived internal noreturn function was not marked NoReturn");
  const llvm::CallInst *dieCall = findCallToName(*caller, "derived_die");
  ok &= expect(dieCall != nullptr, "call to derived_die disappeared");
  if (dieCall != nullptr) {
    ok &= expect(dieCall->getNextNode() != nullptr &&
                     llvm::isa<llvm::UnreachableInst>(dieCall->getNextNode()),
                 "call to derived internal noreturn was not truncated");
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  const notdec::bin2llvm::FunctionSummaryFacts *callerFacts =
      localSsaFunctionFacts(facts, "derived_noreturn_caller");
  ok &= expect(callerFacts != nullptr, "derived caller effect facts missing");
  if (callerFacts != nullptr) {
    auto rbxIt = callerFacts->Registers.find("RBX");
    ok &= expect(rbxIt != callerFacts->Registers.end() &&
                     rbxIt->second.MayBeDefinedMask.isZero(),
                 "derived noreturn dead branch polluted caller RBX MayBeDefined");
  }
  ok &= expect(localSsaMetadataHasRegister(
                   *caller, "notdec.register.summary.preserves", "RBX"),
               "derived noreturn dead branch broke caller RBX preserve");
  return ok && verifyOk(
                   module,
                   "module failed verifier after single-layer derived noreturn");
}

// 多层传递内部 noreturn：caller -> wrap_die -> die -> @exit，两层内部函数
// 都应获 NoReturn，且 caller 在调用 wrap_die 后截断为 unreachable。
bool testDerivedInternalNoReturnMultiLayerTruncates() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-derived-noreturn-multi", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *exitType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i32Type}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::Function *exitFn = llvm::Function::Create(
      exitType, llvm::GlobalValue::ExternalLinkage, "exit", module);

  llvm::Function *die = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "derived_chain_die",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", die));
    builder.CreateCall(exitFn, {llvm::ConstantInt::get(i32Type, 2)});
    builder.CreateRetVoid();
  }
  llvm::Function *wrapDie = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "derived_chain_wrap_die",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", wrapDie));
    builder.CreateCall(die);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "derived_chain_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(wrapDie);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 9), "RDI");
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  die = module.getFunction("derived_chain_die");
  wrapDie = module.getFunction("derived_chain_wrap_die");
  caller = module.getFunction("derived_chain_caller");
  bool ok =
      expect(die != nullptr && wrapDie != nullptr && caller != nullptr,
             "derived noreturn multi-layer functions missing");
  if (!ok) {
    return false;
  }
  ok &= expect(die->hasFnAttribute(llvm::Attribute::NoReturn),
               "deep derived noreturn function was not marked NoReturn");
  ok &= expect(wrapDie->hasFnAttribute(llvm::Attribute::NoReturn),
               "middle derived noreturn function was not marked NoReturn");
  const llvm::CallInst *wrapCall =
      findCallToName(*caller, "derived_chain_wrap_die");
  ok &= expect(wrapCall != nullptr, "call to derived_chain_wrap_die missing");
  if (wrapCall != nullptr) {
    ok &= expect(wrapCall->getNextNode() != nullptr &&
                     llvm::isa<llvm::UnreachableInst>(
                         wrapCall->getNextNode()),
                 "caller of multi-layer derived noreturn was not truncated");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after multi-layer derived noreturn");
}

// 负例：任一可达路径仍能 ret 的内部函数绝不能被标 NoReturn 或截断调用者。
bool testDerivedInternalNoReturnNegativeKeepsReturnPaths() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-derived-noreturn-negative", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *exitType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i32Type}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::Function *exitFn = llvm::Function::Create(
      exitType, llvm::GlobalValue::ExternalLinkage, "exit", module);

  llvm::Function *maybeDie = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "derived_maybe_die",
      module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", maybeDie);
    llvm::BasicBlock *exitBlock =
        llvm::BasicBlock::Create(context, "exit_path", maybeDie);
    llvm::BasicBlock *retBlock =
        llvm::BasicBlock::Create(context, "ret_path", maybeDie);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *cond = loadRegister(builder, rdi, "RDI", "cond");
    llvm::Value *nonzero =
        builder.CreateICmpNE(cond, llvm::ConstantInt::get(i64Type, 0),
                             "cond.nonzero");
    builder.CreateCondBr(nonzero, exitBlock, retBlock);
    builder.SetInsertPoint(exitBlock);
    builder.CreateCall(exitFn, {llvm::ConstantInt::get(i32Type, 1)});
    builder.CreateRetVoid();
    builder.SetInsertPoint(retBlock);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "derived_negative_caller",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(maybeDie);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 7), "RDI");
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  maybeDie = module.getFunction("derived_maybe_die");
  caller = module.getFunction("derived_negative_caller");
  bool ok = expect(maybeDie != nullptr && caller != nullptr,
                   "derived noreturn negative functions missing");
  if (!ok) {
    return false;
  }
  ok &= expect(!maybeDie->hasFnAttribute(llvm::Attribute::NoReturn),
               "function with a reachable return was marked NoReturn");
  bool maybeDieHasReturn = false;
  for (llvm::BasicBlock &block : *maybeDie) {
    maybeDieHasReturn |= llvm::isa<llvm::ReturnInst>(block.getTerminator());
  }
  ok &= expect(maybeDieHasReturn,
               "reachable return path was unexpectedly removed");

  const llvm::CallInst *maybeCall =
      findCallToName(*caller, "derived_maybe_die");
  ok &= expect(maybeCall != nullptr,
               "call to returning internal function disappeared");
  if (maybeCall != nullptr) {
    ok &= expect(maybeCall->getNextNode() != nullptr &&
                     !llvm::isa<llvm::UnreachableInst>(
                         maybeCall->getNextNode()),
                 "call to returning internal function was truncated");
  }
  bool callerHasReturn = false;
  for (llvm::BasicBlock &block : *caller) {
    callerHasReturn |= llvm::isa<llvm::ReturnInst>(block.getTerminator());
  }
  ok &= expect(callerHasReturn,
               "caller return path after returning internal call was lost");
  return ok && verifyOk(
                   module,
                   "module failed verifier after derived noreturn negative");
}

// 不动点幂等：模块完成 noreturn 截断后再次调用
// truncateKnownAndDerivedNoReturnCalls 必须立即返回 false（0 空转），
// 不能把已经紧跟 unreachable 的 noreturn 调用点重复计入 work。
bool testTruncateKnownAndDerivedNoReturnCallsIdempotent() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-truncate-noreturn-idempotent", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "truncate_fixed_point_noreturn_ext", module);

  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  notdec::bin2llvm::NativeExternalPrototype prototype;
  prototype.NoReturn = true;
  prototypes.emplace("truncate_fixed_point_noreturn_ext", prototype);

  llvm::Function *die = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "truncate_fixed_point_die",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", die));
    builder.CreateCall(external);
    builder.CreateRetVoid();
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "truncate_fixed_point_caller", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    builder.CreateCall(die);
    storeRegister(builder, rdi, llvm::ConstantInt::get(i64Type, 9), "RDI");
    builder.CreateRetVoid();
  }

  const bool firstChanged =
      notdec::bin2llvm::truncateKnownAndDerivedNoReturnCalls(module,
                                                             prototypes);
  bool ok = expect(firstChanged,
                   "first noreturn truncation pass did not report changes");
  die = module.getFunction("truncate_fixed_point_die");
  caller = module.getFunction("truncate_fixed_point_caller");
  ok &= expect(die != nullptr && caller != nullptr,
               "noreturn truncation test functions missing");
  if (!ok) {
    return false;
  }
  ok &= expect(die->hasFnAttribute(llvm::Attribute::NoReturn),
               "derived internal noreturn function was not marked NoReturn");
  const llvm::CallInst *dieCall =
      findCallToName(*caller, "truncate_fixed_point_die");
  ok &= expect(dieCall != nullptr, "call to derived noreturn disappeared");
  if (dieCall != nullptr) {
    ok &= expect(dieCall->getNextNode() != nullptr &&
                     llvm::isa<llvm::UnreachableInst>(dieCall->getNextNode()),
                 "derived noreturn call was not truncated to unreachable");
  }

  // 已截断的模块必须是不动点：再次调用不得报告任何截断/派生变化，
  // 否则外层不动点循环会在存在 noreturn 调用的模块上空转到上限。
  const bool secondChanged =
      notdec::bin2llvm::truncateKnownAndDerivedNoReturnCalls(module,
                                                             prototypes);
  ok &= expect(!secondChanged,
               "already truncated module was not a noreturn fixed point");
  return ok && verifyOk(
                   module,
                   "module failed verifier after noreturn idempotence test");
}

// 深互递归 SCC 收敛：64 个函数构成一个调用环，每个函数都有入口读、
// 本地定义和透传出口。求解器必须快速收敛且结果与浅环一致，不能因 SCC
// 反复重排而挂死或产生非保守错误掩码。
bool testLocalSsaEffectSummaryDeepMutuallyRecursiveSccConverges() {
  constexpr unsigned kCycleSize = 64;
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-deep-recursive-scc", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  std::vector<llvm::Function *> functions;
  functions.reserve(kCycleSize);
  for (unsigned index = 0; index < kCycleSize; ++index) {
    functions.push_back(llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        "deep_scc_" + std::to_string(index), module));
  }

  auto emitRdiCall = [&](llvm::IRBuilder<> &builder, llvm::Function *callee,
                         llvm::Value *pre, llvm::StringRef suffix) {
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, pre, std::string(suffix) + ".call_in",
        /*callsiteId=*/1);
    llvm::CallInst *call = builder.CreateCall(callee);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    return notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdi,
        i64Type, 64, 0, pre, std::string(suffix) + ".call_out",
        /*callsiteId=*/1);
  };

  for (unsigned index = 0; index < kCycleSize; ++index) {
    llvm::Function *function = functions[index];
    llvm::Function *callee = functions[(index + 1) % kCycleSize];
    std::string suffix = "deep" + std::to_string(index);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, suffix + ".RDI.entry");
    llvm::Value *sum = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, index + 1),
        suffix + ".sum");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rax,
        i64Type, 64, 0, sum, suffix + ".RAX.exit");
    llvm::Value *post = emitRdiCall(builder, callee, entryRdi, suffix);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdi,
        i64Type, 64, 0, post, suffix + ".RDI.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  const auto start = std::chrono::steady_clock::now();
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  const auto elapsedMs =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();

  bool ok = expect(elapsedMs < 1000,
                   "deep mutually recursive SCC took too long to converge");
  for (unsigned index = 0; index < kCycleSize; ++index) {
    std::string name = "deep_scc_" + std::to_string(index);
    ok &= expectLocalSsaRegister(facts, name, "RDI", 0, ~0ULL, ~0ULL,
                                 "deep scc RDI passthrough");
    ok &= expectLocalSsaRegister(facts, name, "RAX", ~0ULL, 0, 0,
                                 "deep scc RAX local def");
  }

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  for (unsigned index = 0; index < kCycleSize; ++index) {
    std::string name = "deep_scc_" + std::to_string(index);
    llvm::Function *rewritten = module.getFunction(name);
    ok &= expect(rewritten != nullptr, "deep scc rewritten function missing");
    if (rewritten != nullptr) {
      ok &= expect(localSsaMetadataHasRegister(
                       *rewritten, "notdec.register.summary.may_use_entry",
                       "RDI"),
                   "deep scc RDI was not reported as may_use_entry");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after deep recursive SCC test");
}

const notdec::bin2llvm::SummaryRegisterFact *localSsaRegisterFacts(
    const std::map<llvm::Function *,
                   notdec::bin2llvm::FunctionSummaryFacts> &facts,
    llvm::StringRef functionName, llvm::StringRef registerName) {
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, functionName);
  if (functionFacts == nullptr) {
    return nullptr;
  }
  auto it = functionFacts->Registers.find(registerName.str());
  return it == functionFacts->Registers.end() ? nullptr : &it->second;
}

bool localSsaReadExitOriginFacts(llvm::Function &function,
                                 llvm::StringRef registerName,
                                 bool &hasFacts, bool &onlyNonAbi,
                                 bool &onlyNonFloat,
                                 bool *onlySecondaryInt = nullptr) {
  hasFacts = false;
  onlyNonAbi = false;
  onlyNonFloat = false;
  if (onlySecondaryInt != nullptr) {
    *onlySecondaryInt = false;
  }
  llvm::MDNode *metadata = function.getMetadata("notdec.register.summary");
  if (metadata == nullptr) {
    return false;
  }
  std::string wanted = ("name=" + registerName).str();
  for (const llvm::MDOperand &operand : metadata->operands()) {
    auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
    if (node == nullptr) {
      continue;
    }
    bool nameMatch = false;
    bool localHas = false;
    bool localNonAbi = false;
    bool localNonFloat = false;
    bool localSecondaryInt = false;
    for (const llvm::MDOperand &field : node->operands()) {
      auto *text = llvm::dyn_cast_or_null<llvm::MDString>(field.get());
      if (text == nullptr) {
        continue;
      }
      llvm::StringRef value = text->getString();
      if (value == wanted) {
        nameMatch = true;
        continue;
      }
      if (value.consume_front("exit_origin_facts=")) {
        localHas = value == "true";
      } else if (value.consume_front("exit_only_non_abi_clobber=")) {
        localNonAbi = value == "true";
      } else if (value.consume_front("exit_only_non_float_clobber=")) {
        localNonFloat = value == "true";
      } else if (value.consume_front("exit_only_secondary_int_clobber=")) {
        localSecondaryInt = value == "true";
      }
    }
    if (nameMatch) {
      hasFacts = localHas;
      onlyNonAbi = localNonAbi;
      onlyNonFloat = localNonFloat;
      if (onlySecondaryInt != nullptr) {
        *onlySecondaryInt = localSecondaryInt;
      }
      return true;
    }
  }
  return false;
}

bool testLocalSsaEffectSummaryExitOriginNonAbiClobber() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-exit-origin-nonabi", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r9 = createRegisterGlobal(module, "R9");
  llvm::Function *external = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "exit_origin_nonabi_external", module);

  llvm::Function *entryFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "exit_nonabi_entry_passthrough", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", entryFn));
    llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9,
        i64Type, 64, 0, nullptr, "R9.entry");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9,
        i64Type, 64, 0, entryR9, "R9.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *externalClobberFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "exit_nonabi_external_clobber", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", externalClobberFn));
    llvm::Value *entryR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r9,
        i64Type, 64, 0, nullptr, "R9.entry");
    llvm::CallInst *call = builder.CreateCall(external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postR9 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, r9,
        i64Type, 64, 0, entryR9, "R9.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9,
        i64Type, 64, 0, postR9, "R9.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *realFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "exit_nonabi_real_constant", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", realFn));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, r9,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 7), "R9.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *noExitFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "exit_nonabi_no_exit", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", noExitFn));
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  const auto *entryR9 = localSsaRegisterFacts(
      facts, "exit_nonabi_entry_passthrough", "R9");
  ok &= expect(entryR9 != nullptr,
               "non-ABI entry passthrough R9 facts missing");
  if (entryR9 != nullptr) {
    ok &= expect(entryR9->HasExitOriginFacts,
                 "non-ABI entry passthrough R9 missing exit origin facts");
    ok &= expect(entryR9->ExitOnlyNonAbiClobberOrEntry,
                 "non-ABI entry passthrough R9 was not clobber/entry only");
    ok &= expect(!entryR9->ExitOnlyNonFloatClobberOrEntry,
                 "non-ABI register set float exit origin flag");
  }
  const auto *clobberR9 = localSsaRegisterFacts(
      facts, "exit_nonabi_external_clobber", "R9");
  ok &= expect(clobberR9 != nullptr,
               "non-ABI external clobber R9 facts missing");
  if (clobberR9 != nullptr) {
    ok &= expect(clobberR9->HasExitOriginFacts,
                 "non-ABI external clobber R9 missing exit origin facts");
    ok &= expect(clobberR9->ExitOnlyNonAbiClobberOrEntry,
                 "non-ABI external clobber R9 was not clobber/entry only");
  }
  const auto *realR9 = localSsaRegisterFacts(
      facts, "exit_nonabi_real_constant", "R9");
  ok &= expect(realR9 != nullptr, "non-ABI real constant R9 facts missing");
  if (realR9 != nullptr) {
    ok &= expect(realR9->HasExitOriginFacts,
                 "non-ABI real constant R9 missing exit origin facts");
    ok &= expect(!realR9->ExitOnlyNonAbiClobberOrEntry,
                 "non-ABI real constant R9 was marked clobber/entry only");
  }
  const auto *noExitR9 =
      localSsaRegisterFacts(facts, "exit_nonabi_no_exit", "R9");
  ok &= expect(noExitR9 != nullptr, "non-ABI no-exit R9 facts missing");
  if (noExitR9 != nullptr) {
    ok &= expect(noExitR9->HasExitOriginFacts,
                 "non-ABI no-exit R9 missing exit origin facts");
    ok &= expect(!noExitR9->ExitOnlyNonAbiClobberOrEntry,
                 "non-ABI no-exit R9 was marked clobber/entry only");
  }
  const auto *entryRax = localSsaRegisterFacts(
      facts, "exit_nonabi_entry_passthrough", "RAX");
  ok &= expect(entryRax != nullptr && !entryRax->HasExitOriginFacts,
               "ABI output RAX should not carry non-ABI/float origin facts");

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  auto readMetadata = [&](llvm::StringRef functionName, llvm::StringRef reg,
                          bool &hasFacts, bool &onlyNonAbi,
                          bool &onlyNonFloat) {
    llvm::Function *function = module.getFunction(functionName);
    if (function == nullptr) {
      return false;
    }
    return localSsaReadExitOriginFacts(*function, reg, hasFacts, onlyNonAbi,
                                       onlyNonFloat);
  };
  bool hasFacts = false;
  bool onlyNonAbi = false;
  bool onlyNonFloat = false;
  ok &= expect(readMetadata("exit_nonabi_entry_passthrough", "R9", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   hasFacts && onlyNonAbi && !onlyNonFloat,
               "non-ABI entry passthrough R9 metadata readback mismatch");
  ok &= expect(readMetadata("exit_nonabi_external_clobber", "R9", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   hasFacts && onlyNonAbi && !onlyNonFloat,
               "non-ABI external clobber R9 metadata readback mismatch");
  ok &= expect(readMetadata("exit_nonabi_real_constant", "R9", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   hasFacts && !onlyNonAbi && !onlyNonFloat,
               "non-ABI real constant R9 metadata readback mismatch");
  ok &= expect(readMetadata("exit_nonabi_no_exit", "R9", hasFacts, onlyNonAbi,
                            onlyNonFloat) &&
                   hasFacts && !onlyNonAbi,
               "non-ABI no-exit R9 metadata readback mismatch");
  ok &= expect(readMetadata("exit_nonabi_entry_passthrough", "RAX", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   !hasFacts,
               "ABI output RAX metadata unexpectedly has exit origin facts");
  return ok &&
         verifyOk(module, "module failed verifier after non-ABI exit origin test");
}

void attachExitOriginFloatTestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__exit_origin_float_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";

  notdec::bin2llvm::NativeAbiParamEntry input;
  input.MinSize = 1;
  input.MaxSize = 8;
  input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  input.Storage.Name = "RDI";
  input.Storage.Space = "register";
  abi.Inputs.push_back(input);

  notdec::bin2llvm::NativeAbiParamEntry intOutput;
  intOutput.MinSize = 1;
  intOutput.MaxSize = 8;
  intOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  intOutput.Storage.Name = "RAX";
  intOutput.Storage.Space = "register";
  abi.Outputs.push_back(intOutput);

  notdec::bin2llvm::NativeAbiParamEntry floatOutput;
  floatOutput.MinSize = 4;
  floatOutput.MaxSize = 8;
  floatOutput.MetaType = "float";
  floatOutput.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  floatOutput.Storage.Name = "XMM0_Qa";
  floatOutput.Storage.Space = "register";
  abi.Outputs.push_back(floatOutput);

  notdec::bin2llvm::NativeAbiEffect killed;
  killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
  killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
  killed.Storage.Name = "XMM0";
  killed.Storage.Space = "register";
  abi.Effects.push_back(killed);

  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

bool testLocalSsaEffectSummaryExitOriginNonFloatClobber() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-exit-origin-nonfloat", context);
  module.setDataLayout("e-p:64:64");
  attachExitOriginFloatTestAbi(module);
  llvm::Type *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *zmm0 =
      createRegisterGlobal(module, "ZMM0", zmmType, 0, 64);
  llvm::Function *nonFloatExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "exit_origin_nonfloat_ext", module);
  llvm::Function *floatExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "exit_origin_float_ext",
      module);

  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  notdec::bin2llvm::NativeExternalPrototype nonFloatProto;
  nonFloatProto.MaxReturnRegisters = 1;
  nonFloatProto.TypedReturn =
      notdec::bin2llvm::NativeExternalPrototype::ValueType::I64;
  prototypes["exit_origin_nonfloat_ext"] = nonFloatProto;
  notdec::bin2llvm::NativeExternalPrototype floatProto;
  floatProto.MaxReturnRegisters = 1;
  floatProto.TypedReturn =
      notdec::bin2llvm::NativeExternalPrototype::ValueType::Double;
  prototypes["exit_origin_float_ext"] = floatProto;

  llvm::Function *nonFloatClobberFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_exit_nonfloat_clobber", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", nonFloatClobberFn));
    llvm::Value *entryZmm0 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, zmm0,
        zmmType, 512, 0, nullptr, "ZMM0.entry");
    llvm::CallInst *call = builder.CreateCall(nonFloatExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postZmm0 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        zmmType, 512, 0, entryZmm0, "ZMM0.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
        zmmType, 512, 0, postZmm0, "ZMM0.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *realFloatFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_exit_constant_zero", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", realFloatFn));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
        zmmType, 512, 0, llvm::ConstantInt::get(zmmType, 0), "ZMM0.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *floatExternalFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_exit_float_external", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", floatExternalFn));
    llvm::Value *entryZmm0 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, zmm0,
        zmmType, 512, 0, nullptr, "ZMM0.entry");
    llvm::CallInst *call = builder.CreateCall(floatExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postZmm0 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, zmm0,
        zmmType, 512, 0, entryZmm0, "ZMM0.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, zmm0,
        zmmType, 512, 0, postZmm0, "ZMM0.exit");
    builder.CreateRetVoid();
  }

  llvm::Function *noExitFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_exit_no_exit", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", noExitFn));
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  options.Prototypes = &prototypes;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  const auto *clobberZmm =
      localSsaRegisterFacts(facts, "float_exit_nonfloat_clobber", "ZMM0");
  ok &= expect(clobberZmm != nullptr,
               "float non-float clobber ZMM0 facts missing");
  if (clobberZmm != nullptr) {
    ok &= expect(clobberZmm->HasExitOriginFacts,
                 "float non-float clobber ZMM0 missing exit origin facts");
    ok &= expect(clobberZmm->ExitOnlyNonFloatClobberOrEntry,
                 "float non-float clobber ZMM0 was not clobber/entry only");
    ok &= expect(!clobberZmm->ExitOnlyNonAbiClobberOrEntry,
                 "float ABI output ZMM0 set non-ABI exit origin flag");
  }
  const auto *constantZmm =
      localSsaRegisterFacts(facts, "float_exit_constant_zero", "ZMM0");
  ok &= expect(constantZmm != nullptr,
               "float constant zero ZMM0 facts missing");
  if (constantZmm != nullptr) {
    ok &= expect(constantZmm->HasExitOriginFacts,
                 "float constant zero ZMM0 missing exit origin facts");
    ok &= expect(!constantZmm->ExitOnlyNonFloatClobberOrEntry,
                 "float constant zero ZMM0 was marked non-float clobber only");
  }
  const auto *floatExternalZmm =
      localSsaRegisterFacts(facts, "float_exit_float_external", "ZMM0");
  ok &= expect(floatExternalZmm != nullptr,
               "float external return ZMM0 facts missing");
  if (floatExternalZmm != nullptr) {
    ok &= expect(floatExternalZmm->HasExitOriginFacts,
                 "float external return ZMM0 missing exit origin facts");
    ok &= expect(!floatExternalZmm->ExitOnlyNonFloatClobberOrEntry,
                 "float external return ZMM0 was marked non-float clobber only");
  }
  const auto *noExitZmm =
      localSsaRegisterFacts(facts, "float_exit_no_exit", "ZMM0");
  ok &= expect(noExitZmm != nullptr, "float no-exit ZMM0 facts missing");
  if (noExitZmm != nullptr) {
    ok &= expect(noExitZmm->HasExitOriginFacts,
                 "float no-exit ZMM0 missing exit origin facts");
    ok &= expect(noExitZmm->ExitOnlyNonFloatClobberOrEntry,
                 "float no-exit ZMM0 should be exit-only clobber/entry");
  }

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  auto readMetadata = [&](llvm::StringRef functionName, llvm::StringRef reg,
                          bool &hasFacts, bool &onlyNonAbi,
                          bool &onlyNonFloat) {
    llvm::Function *function = module.getFunction(functionName);
    if (function == nullptr) {
      return false;
    }
    return localSsaReadExitOriginFacts(*function, reg, hasFacts, onlyNonAbi,
                                       onlyNonFloat);
  };
  bool hasFacts = false;
  bool onlyNonAbi = false;
  bool onlyNonFloat = false;
  ok &= expect(readMetadata("float_exit_nonfloat_clobber", "ZMM0", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   hasFacts && !onlyNonAbi && onlyNonFloat,
               "float non-float clobber ZMM0 metadata readback mismatch");
  ok &= expect(readMetadata("float_exit_constant_zero", "ZMM0", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   hasFacts && !onlyNonAbi && !onlyNonFloat,
               "float constant zero ZMM0 metadata readback mismatch");
  ok &= expect(readMetadata("float_exit_float_external", "ZMM0", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   hasFacts && !onlyNonAbi && !onlyNonFloat,
               "float external return ZMM0 metadata readback mismatch");
  ok &= expect(readMetadata("float_exit_no_exit", "ZMM0", hasFacts,
                            onlyNonAbi, onlyNonFloat) &&
                   hasFacts && !onlyNonAbi && onlyNonFloat,
               "float no-exit ZMM0 metadata readback mismatch");
  return ok && verifyOk(
                   module,
                   "module failed verifier after non-float exit origin test");
}

void attachExitOriginI386TestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__exit_origin_i386_test";
  abi.StackPointerRegister = "ESP";
  abi.StackPointerSpace = "register";
  for (const char *name : {"EAX", "EDX"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 4;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    output.Storage.Space = "register";
    abi.Outputs.push_back(output);
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    killed.Storage.Space = "register";
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

void attachExitOriginAArch64TestAbi(llvm::Module &module) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__exit_origin_aarch64_test";
  abi.StackPointerRegister = "sp";
  abi.StackPointerSpace = "register";
  for (const char *name : {"x0", "x1"}) {
    notdec::bin2llvm::NativeAbiParamEntry output;
    output.MinSize = 1;
    output.MaxSize = 8;
    output.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    output.Storage.Name = name;
    output.Storage.Space = "register";
    abi.Outputs.push_back(output);
    notdec::bin2llvm::NativeAbiEffect killed;
    killed.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killed.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    killed.Storage.Name = name;
    killed.Storage.Space = "register";
    abi.Effects.push_back(killed);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

// 次级整数 ABI 输出 RDX 的出口来源摘要：
// 1) 正例：入口透传 + 已知不返回次级整数槽的外部 clobber → 纯 clobber/入口；
// 2) 负例 1：本地常量定义 RDX（真实多返回）→ 非纯 clobber/入口；
// 3) 负例 2：未知外部 clobber → 保守非纯 clobber/入口。
bool testLocalSsaEffectSummaryExitOriginSecondaryIntClobber() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-exit-origin-secondary-int", context);
  module.setDataLayout("e-p:64:64");
  attachMultiOutputTestAbi(module);
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *condition = new llvm::GlobalVariable(
      module, i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "secondary_int_condition");
  llvm::Function *knownExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "exit_origin_secondary_known_ext", module);
  llvm::Function *unknownExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "exit_origin_secondary_unknown_ext", module);
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  notdec::bin2llvm::NativeExternalPrototype knownProto;
  knownProto.MaxReturnRegisters = 1;
  knownProto.TypedReturn =
      notdec::bin2llvm::NativeExternalPrototype::ValueType::I64;
  prototypes["exit_origin_secondary_known_ext"] = knownProto;

  llvm::Function *clobberFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "secondary_int_known_external_clobber", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", clobberFn);
    llvm::BasicBlock *callBlock =
        llvm::BasicBlock::Create(context, "call", clobberFn);
    llvm::BasicBlock *early =
        llvm::BasicBlock::Create(context, "early", clobberFn);
    llvm::IRBuilder<> entryBuilder(entry);
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        entryBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    llvm::Value *take = entryBuilder.CreateLoad(i1Type, condition, "take");
    entryBuilder.CreateCondBr(take, callBlock, early);
    llvm::IRBuilder<> callBuilder(callBlock);
    llvm::CallInst *call = callBuilder.CreateCall(knownExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx,
        i64Type, 64, 0, entryRdx, "RDX.call_out.known", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        callBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64Type, 64, 0, postRdx, "RDX.exit.known");
    callBuilder.CreateRetVoid();
    llvm::IRBuilder<> earlyBuilder(early);
    notdec::bin2llvm::createNativeRegisterBoundary(
        earlyBuilder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64Type, 64, 0, entryRdx, "RDX.exit.known.early");
    earlyBuilder.CreateRetVoid();
  }

  llvm::Function *unknownFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "secondary_int_unknown_external_clobber", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", unknownFn));
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry.unknown");
    llvm::CallInst *call = builder.CreateCall(unknownExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx,
        i64Type, 64, 0, entryRdx, "RDX.call_out.unknown", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64Type, 64, 0, postRdx, "RDX.exit.unknown");
    builder.CreateRetVoid();
  }

  llvm::Function *localFn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "secondary_int_local_constant", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", localFn));
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 7), "RDX.exit.local");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  options.Prototypes = &prototypes;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  const auto *clobberRdx = localSsaRegisterFacts(
      facts, "secondary_int_known_external_clobber", "RDX");
  ok &= expect(clobberRdx != nullptr,
               "secondary int known external clobber RDX facts missing");
  if (clobberRdx != nullptr) {
    ok &= expect(clobberRdx->HasExitOriginFacts,
                 "secondary int known external clobber RDX missing exit "
                 "origin facts");
    ok &= expect(clobberRdx->ExitOnlySecondaryIntClobberOrEntry,
                 "secondary int known external clobber RDX was not "
                 "clobber/entry only");
    ok &= expect(!clobberRdx->ExitOnlyNonAbiClobberOrEntry &&
                     !clobberRdx->ExitOnlyNonFloatClobberOrEntry,
                 "secondary int RDX set unrelated exit origin flags");
  }
  const auto *unknownRdx = localSsaRegisterFacts(
      facts, "secondary_int_unknown_external_clobber", "RDX");
  ok &= expect(unknownRdx != nullptr,
               "secondary int unknown external RDX facts missing");
  if (unknownRdx != nullptr) {
    ok &= expect(unknownRdx->HasExitOriginFacts,
                 "secondary int unknown external RDX missing exit origin "
                 "facts");
    ok &= expect(!unknownRdx->ExitOnlySecondaryIntClobberOrEntry,
                 "unknown external clobber RDX was marked clobber/entry only");
  }
  const auto *localRdx =
      localSsaRegisterFacts(facts, "secondary_int_local_constant", "RDX");
  ok &= expect(localRdx != nullptr,
               "secondary int local constant RDX facts missing");
  if (localRdx != nullptr) {
    ok &= expect(localRdx->HasExitOriginFacts,
                 "secondary int local constant RDX missing exit origin facts");
    ok &= expect(!localRdx->ExitOnlySecondaryIntClobberOrEntry,
                 "local constant RDX was marked clobber/entry only");
  }
  const auto *primaryRax = localSsaRegisterFacts(
      facts, "secondary_int_known_external_clobber", "RAX");
  ok &= expect(primaryRax != nullptr && !primaryRax->HasExitOriginFacts,
               "primary ABI output RAX should not carry secondary int origin "
               "facts");

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  auto readMetadata = [&](llvm::StringRef functionName, llvm::StringRef reg,
                          bool &hasFacts, bool &onlyNonAbi,
                          bool &onlyNonFloat, bool &onlySecondaryInt) {
    llvm::Function *function = module.getFunction(functionName);
    if (function == nullptr) {
      return false;
    }
    return localSsaReadExitOriginFacts(*function, reg, hasFacts, onlyNonAbi,
                                       onlyNonFloat, &onlySecondaryInt);
  };
  bool hasFacts = false;
  bool onlyNonAbi = false;
  bool onlyNonFloat = false;
  bool onlySecondaryInt = false;
  ok &= expect(readMetadata("secondary_int_known_external_clobber", "RDX",
                            hasFacts, onlyNonAbi, onlyNonFloat,
                            onlySecondaryInt) &&
                   hasFacts && onlySecondaryInt && !onlyNonAbi &&
                   !onlyNonFloat,
               "secondary int known external clobber RDX metadata readback "
               "mismatch");
  ok &= expect(readMetadata("secondary_int_unknown_external_clobber", "RDX",
                            hasFacts, onlyNonAbi, onlyNonFloat,
                            onlySecondaryInt) &&
                   hasFacts && !onlySecondaryInt,
               "unknown external clobber RDX metadata readback mismatch");
  ok &= expect(readMetadata("secondary_int_local_constant", "RDX", hasFacts,
                            onlyNonAbi, onlyNonFloat, onlySecondaryInt) &&
                   hasFacts && !onlySecondaryInt,
               "local constant RDX metadata readback mismatch");
  ok &= expect(readMetadata("secondary_int_known_external_clobber", "RAX",
                            hasFacts, onlyNonAbi, onlyNonFloat,
                            onlySecondaryInt) &&
                   !hasFacts,
               "primary RAX metadata unexpectedly has exit origin facts");

  // 生产反序列化路径（NativeRegisterDemandAnalysis 的 metadata 读取端）：
  // 确认 exit_only_secondary_int_clobber=true 被正确解析。
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts>
      parsedFacts =
          notdec::bin2llvm::demand_detail::readRegisterSummaryFacts(module);
  const auto *parsedClobber = localSsaRegisterFacts(
      parsedFacts, "secondary_int_known_external_clobber", "RDX");
  ok &= expect(parsedClobber != nullptr && parsedClobber->HasExitOriginFacts &&
                   parsedClobber->ExitOnlySecondaryIntClobberOrEntry,
               "secondary int clobber metadata deserialization mismatch");
  const auto *parsedUnknown = localSsaRegisterFacts(
      parsedFacts, "secondary_int_unknown_external_clobber", "RDX");
  ok &= expect(parsedUnknown != nullptr && parsedUnknown->HasExitOriginFacts &&
                   !parsedUnknown->ExitOnlySecondaryIntClobberOrEntry,
               "secondary int unknown metadata deserialization mismatch");

  return ok && verifyOk(
                   module,
                   "module failed verifier after secondary int exit origin "
                   "test");
}

// 负例 3：i386 32 位目标上，TypedReturn == I64 的外部函数走 EAX:EDX 双
// 整型寄存器返回，EDX 是真实返回位，不能标记为纯 clobber/入口。
bool testLocalSsaEffectSummaryExitOriginSecondaryIntI386I64Return() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-exit-origin-secondary-int-i386", context);
  module.setDataLayout("e-p:32:32");
  attachExitOriginI386TestAbi(module);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  (void)createRegisterGlobal(module, "EAX", i32Type, 0, 4);
  llvm::GlobalVariable *edx = createRegisterGlobal(module, "EDX", i32Type, 0, 4);
  llvm::Function *i64External = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "exit_origin_i386_i64_ext",
      module);
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  notdec::bin2llvm::NativeExternalPrototype i64Proto;
  i64Proto.MaxReturnRegisters = 1;
  i64Proto.TypedReturn =
      notdec::bin2llvm::NativeExternalPrototype::ValueType::I64;
  prototypes["exit_origin_i386_i64_ext"] = i64Proto;

  llvm::Function *fn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "secondary_int_i386_i64_return", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", fn));
    llvm::Value *entryEdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, edx,
        i32Type, 32, 0, nullptr, "EDX.entry");
    llvm::CallInst *call = builder.CreateCall(i64External);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postEdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, edx,
        i32Type, 32, 0, entryEdx, "EDX.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, edx,
        i32Type, 32, 0, postEdx, "EDX.exit");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  options.Prototypes = &prototypes;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  const auto *edxFact =
      localSsaRegisterFacts(facts, "secondary_int_i386_i64_return", "EDX");
  ok &= expect(edxFact != nullptr, "i386 secondary int EDX facts missing");
  if (edxFact != nullptr) {
    ok &= expect(edxFact->HasExitOriginFacts,
                 "i386 secondary int EDX missing exit origin facts");
    ok &= expect(!edxFact->ExitOnlySecondaryIntClobberOrEntry,
                 "i386 I64 external return EDX was marked clobber/entry only");
  }

  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  llvm::Function *rewritten =
      module.getFunction("secondary_int_i386_i64_return");
  bool hasFacts = false;
  bool onlyNonAbi = false;
  bool onlyNonFloat = false;
  bool onlySecondaryInt = true;
  ok &= expect(rewritten != nullptr &&
                   localSsaReadExitOriginFacts(*rewritten, "EDX", hasFacts,
                                               onlyNonAbi, onlyNonFloat,
                                               &onlySecondaryInt) &&
                   hasFacts && !onlySecondaryInt,
               "i386 I64 external return EDX metadata readback mismatch");

  return ok &&
         verifyOk(module,
                  "module failed verifier after i386 secondary int exit origin "
                  "test");
}

// 负例 4：AArch64 上内置 __divti3 的 ReturnSlots 写的是旧 x86 名
// {RAX, RDX}，必须映射为活动 ABI 的 {x0, x1} 后再判断；x1 是真实返回的
// 次级整数寄存器，不能标记为纯 clobber/入口。
bool testLocalSsaEffectSummaryExitOriginSecondaryIntAArch64DivTi3Return() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-exit-origin-secondary-int-aarch64", context);
  module.setDataLayout("e-p:64:64");
  attachExitOriginAArch64TestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  (void)createRegisterGlobal(module, "x0");
  llvm::GlobalVariable *x1 = createRegisterGlobal(module, "x1");
  llvm::Function *divti3 = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage, "__divti3", module);
  llvm::Function *fn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "secondary_int_aarch64_divti3_return", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", fn));
    llvm::Value *entryX1 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, x1,
        i64Type, 64, 0, nullptr, "x1.entry.aarch64");
    llvm::CallInst *call = builder.CreateCall(divti3);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postX1 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, x1,
        i64Type, 64, 0, entryX1, "x1.call_out.divti3", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, x1,
        i64Type, 64, 0, postX1, "x1.exit.aarch64");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  options.Prototypes = &notdec::bin2llvm::defaultNativeExternalPrototypes();
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  const auto *x1Fact = localSsaRegisterFacts(
      facts, "secondary_int_aarch64_divti3_return", "x1");
  ok &= expect(x1Fact != nullptr, "AArch64 __divti3 x1 facts missing");
  if (x1Fact != nullptr) {
    ok &= expect(x1Fact->HasExitOriginFacts,
                 "AArch64 __divti3 x1 missing exit origin facts");
    ok &= expect(!x1Fact->ExitOnlySecondaryIntClobberOrEntry,
                 "AArch64 __divti3 x1 was marked clobber/entry only after "
                 "RDX->x1 mapping");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after AArch64 secondary int exit "
                  "origin test");
}

// 负例 5：只有 arity、没有 TypedReturn / ReturnSlots 的外部原型（默认
// MaxReturnRegisters == 1）返回值是否占次级整数槽未知，必须保守视为可能。
bool testLocalSsaEffectSummaryExitOriginSecondaryIntArityOnlyPrototype() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-exit-origin-secondary-int-arity", context);
  module.setDataLayout("e-p:64:64");
  attachMultiOutputTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Function *arityExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "exit_origin_secondary_arity_ext", module);
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  notdec::bin2llvm::NativeExternalPrototype arityProto;
  arityProto.FixedArgs = 1;
  prototypes["exit_origin_secondary_arity_ext"] = arityProto;

  llvm::Function *fn = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "secondary_int_arity_only_external", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", fn));
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry.arity");
    llvm::CallInst *call = builder.CreateCall(arityExternal);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx,
        i64Type, 64, 0, entryRdx, "RDX.call_out.arity", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64Type, 64, 0, postRdx, "RDX.exit.arity");
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  options.Prototypes = &prototypes;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  ok &= expect(arityProto.MaxReturnRegisters == 1 &&
                   !arityProto.TypedReturn.has_value() &&
                   arityProto.ReturnSlots.empty(),
               "arity-only prototype fixture lost its default shape");
  const auto *rdxFact = localSsaRegisterFacts(
      facts, "secondary_int_arity_only_external", "RDX");
  ok &= expect(rdxFact != nullptr,
               "arity-only external prototype RDX facts missing");
  if (rdxFact != nullptr) {
    ok &= expect(rdxFact->HasExitOriginFacts,
                 "arity-only external prototype missing exit origin facts");
    ok &= expect(!rdxFact->ExitOnlySecondaryIntClobberOrEntry,
                 "arity-only external prototype was marked clobber/entry only");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after arity-only secondary int exit "
                  "origin test");
}

// 正例 4：NoReturn / MaxReturnRegisters == 0 的外部原型明确不返回次级整数
// 槽，出口应标记为纯 clobber/入口。
bool testLocalSsaEffectSummaryExitOriginSecondaryIntNoReturnPrototype() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-exit-origin-secondary-int-noreturn", context);
  module.setDataLayout("e-p:64:64");
  attachMultiOutputTestAbi(module);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  (void)createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Function *noReturnExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "exit_origin_secondary_noreturn_ext", module);
  llvm::Function *zeroReturnExternal = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "exit_origin_secondary_zero_return_ext", module);
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  notdec::bin2llvm::NativeExternalPrototype noReturnProto;
  noReturnProto.NoReturn = true;
  prototypes["exit_origin_secondary_noreturn_ext"] = noReturnProto;
  notdec::bin2llvm::NativeExternalPrototype zeroReturnProto;
  zeroReturnProto.MaxReturnRegisters = 0;
  prototypes["exit_origin_secondary_zero_return_ext"] = zeroReturnProto;

  auto buildClobberFn = [&](llvm::StringRef functionName,
                            llvm::Function *external) {
    llvm::Function *fn = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, functionName, module);
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", fn));
    std::string entryName = (functionName + ".RDX.entry").str();
    std::string callOutName = (functionName + ".RDX.call_out").str();
    std::string exitName = (functionName + ".RDX.exit").str();
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, entryName);
    llvm::CallInst *call = builder.CreateCall(external);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    llvm::Value *postRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, rdx,
        i64Type, 64, 0, entryRdx, callOutName, 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64Type, 64, 0, postRdx, exitName);
    builder.CreateRetVoid();
    return fn;
  };
  (void)buildClobberFn("secondary_int_noreturn_external", noReturnExternal);
  (void)buildClobberFn("secondary_int_zero_return_external",
                       zeroReturnExternal);

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  options.Prototypes = &prototypes;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);

  bool ok = true;
  ok &= expect(noReturnProto.NoReturn &&
                   noReturnProto.MaxReturnRegisters == 1,
               "NoReturn prototype fixture lost its default shape");
  ok &= expect(!zeroReturnProto.NoReturn &&
                   zeroReturnProto.MaxReturnRegisters == 0,
               "MaxReturnRegisters==0 prototype fixture lost its shape");
  const auto *noReturnRdx = localSsaRegisterFacts(
      facts, "secondary_int_noreturn_external", "RDX");
  ok &= expect(noReturnRdx != nullptr, "NoReturn external RDX facts missing");
  if (noReturnRdx != nullptr) {
    ok &= expect(noReturnRdx->HasExitOriginFacts,
                 "NoReturn external RDX missing exit origin facts");
    ok &= expect(noReturnRdx->ExitOnlySecondaryIntClobberOrEntry,
                 "NoReturn external RDX was not marked clobber/entry only");
  }
  const auto *zeroReturnRdx = localSsaRegisterFacts(
      facts, "secondary_int_zero_return_external", "RDX");
  ok &= expect(zeroReturnRdx != nullptr,
               "MaxReturnRegisters==0 external RDX facts missing");
  if (zeroReturnRdx != nullptr) {
    ok &= expect(zeroReturnRdx->HasExitOriginFacts,
                 "MaxReturnRegisters==0 external RDX missing exit origin "
                 "facts");
    ok &= expect(zeroReturnRdx->ExitOnlySecondaryIntClobberOrEntry,
                 "MaxReturnRegisters==0 external RDX was not marked "
                 "clobber/entry only");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after NoReturn secondary int exit "
                  "origin test");
}

bool testKnownVarArgTailDropsTrailingConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("localssa-vararg-consumed-tail", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "__isoc99_sscanf", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "diropen_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 0x1000), "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, rdx, "RDX", "rdx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64, 0x90900), "flags");
  storeRegister(builder, rdx, flags, "RDX");
  llvm::Value *copied = loadRegister(builder, rdx, "RDX", "flags.copy");
  storeRegister(builder, rsi, copied, "RSI");
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("diropen_like");
  bool ok = expect(function != nullptr, "consumed-tail caller disappeared");
  if (function == nullptr) {
    return false;
  }
  auto countCallInsFor = [&](llvm::GlobalVariable *global) {
    unsigned count = 0;
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      auto info = notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (info &&
          info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
          info->Global == global) {
        ++count;
      }
    }
    return count;
  };
  ok &= expect(countCallInsFor(rdx) == 0,
               "known vararg kept the trailing consumed RDX tail");
  ok &= expect(countCallInsFor(rsi) == 1,
               "known vararg dropped the fixed RSI argument");
  return ok && verifyOk(module, "consumed-tail local SSA failed verifier");
}

bool testKnownVarArgTailKeepsConsumedLocalBeforeNewTail() {
  llvm::LLVMContext context;
  llvm::Module module("localssa-vararg-consumed-before-new", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "__isoc99_sscanf", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "diropen_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 0x1000), "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, rdx, "RDX", "rdx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64, 0x90900), "flags");
  storeRegister(builder, rdx, flags, "RDX");
  llvm::Value *copied = loadRegister(builder, rdx, "RDX", "flags.copy");
  storeRegister(builder, rsi, copied, "RSI");
  storeRegister(builder, rcx, llvm::ConstantInt::get(i64, 7), "RCX");
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("diropen_like");
  bool ok = expect(function != nullptr, "consumed-before-new caller disappeared");
  if (function == nullptr) {
    return false;
  }
  auto countCallInsFor = [&](llvm::GlobalVariable *global) {
    unsigned count = 0;
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      auto info = notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (info &&
          info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
          info->Global == global) {
        ++count;
      }
    }
    return count;
  };
  ok &= expect(countCallInsFor(rdx) == 1,
               "trailing-trim rule dropped the consumed RDX slot early");
  ok &= expect(countCallInsFor(rcx) == 1,
               "trailing-trim rule dropped a real RCX vararg");
  return ok && verifyOk(module, "consumed-before-new local SSA failed verifier");
}

bool testKnownVarArgTailKeepsIndependentComputedValue() {
  llvm::LLVMContext context;
  llvm::Module module("localssa-vararg-independent-tail", context);
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  (void)createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)createRegisterGlobal(module, "RCX");
  auto *i64 = llvm::Type::getInt64Ty(context);

  auto *callType = llvm::FunctionType::get(llvm::Type::getVoidTy(context), {});
  llvm::Function *external = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "__isoc99_sscanf", module);
  llvm::Function *function = llvm::Function::Create(
      callType, llvm::GlobalValue::ExternalLinkage, "diropen_like", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  storeRegister(builder, rdi, llvm::ConstantInt::get(i64, 0x1000), "RDI");
  llvm::Value *rdxEntry = loadRegister(builder, rdx, "RDX", "rdx.entry");
  llvm::Value *flags = builder.CreateOr(
      rdxEntry, llvm::ConstantInt::get(i64, 0x90900), "flags");
  storeRegister(builder, rdx, flags, "RDX");
  builder.CreateCall(callType, external);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  function = module.getFunction("diropen_like");
  bool ok = expect(function != nullptr, "independent-tail caller disappeared");
  if (function == nullptr) {
    return false;
  }
  auto countCallInsFor = [&](llvm::GlobalVariable *global) {
    unsigned count = 0;
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      auto info = notdec::bin2llvm::parseNativeRegisterBoundary(*call);
      if (info &&
          info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
          info->Global == global) {
        ++count;
      }
    }
    return count;
  };
  ok &= expect(countCallInsFor(rdx) == 1,
               "independent RDX vararg was dropped");
  return ok && verifyOk(module, "independent-tail local SSA failed verifier");
}

bool hasShiftThenTrunc(llvm::Function &function, uint64_t shiftBits,
                       llvm::Type *truncType) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
    if (binary == nullptr || binary->getOpcode() != llvm::Instruction::LShr) {
      continue;
    }
    auto *amount = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
    if (amount == nullptr || amount->getZExtValue() != shiftBits) {
      continue;
    }
    for (llvm::User *use : binary->users()) {
      auto *trunc = llvm::dyn_cast<llvm::TruncInst>(use);
      if (trunc != nullptr && trunc->getType() == truncType) {
        return true;
      }
    }
  }
  return false;
}

bool functionHasResidualPartialRead(llvm::Function &function) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        notdec::bin2llvm::isNativeRegisterPartialReadName(
            call->getCalledFunction()->getName())) {
      return true;
    }
  }
  return false;
}

bool moduleContainsPoison(llvm::Module &module) {
  for (llvm::Function &function : module) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      for (llvm::Value *operand : inst.operands()) {
        if (llvm::isa<llvm::PoisonValue>(operand)) {
          return true;
        }
      }
    }
  }
  std::string ir;
  llvm::raw_string_ostream os(ir);
  module.print(os, nullptr);
  os.flush();
  return ir.find("poison") != std::string::npos;
}

// 回归：64 位标量/MMX 寄存器仅有末端对齐的窄 partial_read（[48:16] 与
// [32:32]）时，plannedRangesCovering 只能返回精确拼接的计划区间。计划区间
// [0:64] 不得被误判为精确覆盖 [48:16]，否则 insertBitsIntoInteger 的无符号
// 回绕会生成非法 `shl i64, i16 -48` / poison；正确路径应先从入口整宽值
// 提取高位（lshr 48 + trunc i16 / lshr 32 + trunc i32）。
bool testEndAlignedNarrowPartialReadCoveringPrecision() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-end-aligned-narrow-read", context);
  attachTestAbi(module);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  llvm::GlobalVariable *mm0 = createRegisterGlobal(module, "MM0");
  auto *sink16 = new llvm::GlobalVariable(
      module, i16Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "end_aligned_narrow_sink16");
  auto *sink32 = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "end_aligned_narrow_sink32");
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::Function *user = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "end_aligned_narrow_read_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);

  llvm::Function *partialRead16 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, mm0->getType(), i16Type, 64, 16);
  llvm::Function *partialRead32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, mm0->getType(), i32Type, 64, 32);
  llvm::Value *high16 = builder.CreateCall(
      partialRead16, {mm0, builder.getInt64(48)}, "mm0.high16");
  builder.CreateStore(high16, sink16);
  llvm::Value *high32 = builder.CreateCall(
      partialRead32, {mm0, builder.getInt64(32)}, "mm0.high32");
  builder.CreateStore(high32, sink32);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten =
      module.getFunction("end_aligned_narrow_read_user");
  bool ok = expect(rewritten != nullptr,
                   "end-aligned narrow read user function is missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(!moduleContainsPoison(module),
               "end-aligned narrow partial_read produced poison in IR");
  ok &= expect(!functionHasResidualPartialRead(*rewritten),
               "end-aligned narrow partial_read was not lowered");
  ok &= expect(hasShiftThenTrunc(*rewritten, 48, i16Type),
               "partial_read [48:16] did not lower to lshr 48 + trunc i16");
  ok &= expect(hasShiftThenTrunc(*rewritten, 32, i32Type),
               "partial_read [32:32] did not lower to lshr 32 + trunc i32");
  return ok &&
         verifyOk(module,
                  "module failed verifier after end-aligned narrow read test");
}

// 回归：寄存器仅有 [0:16] 写（或全宽写）时，末端对齐的 [8:8] / [48:16]
// 窄读不能被 [0:16] / [0:64] 计划区间误判为精确覆盖。窄读放在写之前，
// 避免当前定义快路径（tryCurrentCoveredAccess）掩盖 plannedRangesCovering
// 的错配。
bool testEndAlignedNarrowReadAfterPartialWriteRange() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-narrow-read-after-narrow-write", context);
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  llvm::GlobalVariable *mm1 = createRegisterGlobal(module, "MM1");
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *sink8 = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "narrow_read_after_write_sink8");
  auto *sink16 = new llvm::GlobalVariable(
      module, i16Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "narrow_read_after_write_sink16");
  auto *userType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {i16Type, i64Type}, false);
  llvm::Function *user = llvm::Function::Create(
      userType, llvm::GlobalValue::InternalLinkage,
      "narrow_read_after_write_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);

  llvm::Function *partialRead8 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, mm1->getType(), i8Type, 64, 8);
  llvm::Function *partialRead16 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, mm2->getType(), i16Type, 64, 16);
  llvm::Function *partialWrite16 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, mm1->getType(), i16Type, 64, 16);

  // MM1: [8:8] 读落在 [0:16] 计划区间的末端。
  llvm::Value *narrow8 = builder.CreateCall(
      partialRead8, {mm1, builder.getInt64(8)}, "mm1.narrow8");
  builder.CreateStore(narrow8, sink8);
  builder.CreateCall(partialWrite16,
                     {mm1, user->getArg(0), builder.getInt64(0)});

  // MM2: [48:16] 读落在全宽 [0:64] 计划区间的末端。
  llvm::Value *narrow16 = builder.CreateCall(
      partialRead16, {mm2, builder.getInt64(48)}, "mm2.narrow16");
  builder.CreateStore(narrow16, sink16);
  storeRegister(builder, mm2, user->getArg(1), "MM2");
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten =
      module.getFunction("narrow_read_after_write_user");
  bool ok = expect(rewritten != nullptr,
                   "narrow read after partial write user is missing");
  if (rewritten == nullptr) {
    return false;
  }
  ok &= expect(!moduleContainsPoison(module),
               "narrow read after partial write produced poison in IR");
  ok &= expect(!functionHasResidualPartialRead(*rewritten),
               "narrow read after partial write was not lowered");
  ok &= expect(hasShiftThenTrunc(*rewritten, 8, i8Type),
               "partial_read [8:8] in [0:16] range did not lower to "
               "lshr 8 + trunc i8");
  ok &= expect(hasShiftThenTrunc(*rewritten, 48, i16Type),
               "partial_read [48:16] in full-width range did not lower to "
               "lshr 48 + trunc i16");
  return ok && verifyOk(
                   module,
                   "module failed verifier after narrow read/write range test");
}

// 正例 1（模拟 FUN_620250）：2 层 vtable 指针链 `RDX = *RDI;
// RAX = *(RDX + 88); call *RAX`。RDX 是调用目标加载链上的中间指针，
// 必须标 ConsumedLocal；RSI 未写，间接调用只推断 1 参 [RDI]。
bool testIndirectCallVtableChainIntermediateMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vtable-chain-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_vtable_chain_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    // RDX = *RDI; RAX = *(RDX + 88); call *RAX.
    llvm::Value *vtable = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "vtable");
    llvm::Value *targetAddr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 88), "slot.addr");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType), "slot.fn");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, vtable, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "vtable chain callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->ConsumedLocal,
                 "untouched RSI slot in vtable chain misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "vtable chain intermediate RDX was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "vtable chain indirect call did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after vtable chain consumed test");
}

// 正例 2（模拟 PySequence_Size）：3 层 type-slot 指针链
// `RDX = *(RDI + 8); RAX = *(RDX + 104); RAX = *RAX; call *RAX`。
// RDX 是调用目标加载链上的中间指针，必须标 ConsumedLocal；RSI 未写，
// 间接调用只推断 1 参 [RDI]。
bool testIndirectCallTypeSlotChainIntermediateMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-type-slot-chain-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_type_slot_chain_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    // RDX = *(RDI + 8); RAX = *(RDX + 104); RAX = *RAX; call *RAX.
    llvm::Value *obTypeAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 8), "ob_type.addr");
    llvm::Value *obType = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(obTypeAddr, ptrType), "ob_type");
    llvm::Value *slotAddr = builder.CreateAdd(
        obType, llvm::ConstantInt::get(i64Type, 104), "tp_as.addr");
    llvm::Value *slot = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(slotAddr, ptrType), "tp_as.slot");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(slot, ptrType), "slot.fn");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, obType, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "type-slot chain callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->ConsumedLocal,
                 "untouched RSI slot in type-slot chain misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "type-slot chain intermediate RDX was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "type-slot chain indirect call did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after type-slot chain consumed test");
}

llvm::Value *createLosslessBitSegment(llvm::IRBuilder<> &builder,
                                      llvm::Value *source,
                                      unsigned segmentOffset,
                                      unsigned segmentWidth,
                                      const llvm::Twine &prefix) {
  llvm::LLVMContext &context = builder.getContext();
  llvm::Type *resultType = source->getType();
  llvm::Value *segment = source;
  if (segmentOffset != 0) {
    segment = builder.CreateLShr(
        source, llvm::ConstantInt::get(resultType, segmentOffset),
        prefix + ".lshr");
  }
  llvm::Value *low = builder.CreateTrunc(
      segment, llvm::IntegerType::get(context, segmentWidth),
      prefix + ".trunc");
  llvm::Value *extended =
      builder.CreateZExt(low, resultType, prefix + ".zext");
  if (segmentOffset != 0) {
    extended = builder.CreateShl(
        extended, llvm::ConstantInt::get(resultType, segmentOffset),
        prefix + ".shl");
  }
  return extended;
}

llvm::Value *createLosslessBitReassembly(
    llvm::IRBuilder<> &builder, llvm::Value *source,
    std::initializer_list<std::pair<unsigned, unsigned>> segments,
    const llvm::Twine &prefix) {
  llvm::Value *result = nullptr;
  unsigned index = 0;
  for (const auto &[offset, width] : segments) {
    llvm::Value *segment = createLosslessBitSegment(
        builder, source, offset, width,
        prefix + "." + llvm::Twine(index++));
    if (result == nullptr) {
      result = segment;
    } else {
      result = builder.CreateOr(
          result, segment, prefix + ".or" + llvm::Twine(index));
    }
  }
  return result;
}

// 正例 1（模拟 FUN_620650 的 2 段 i8 + i56@8 位重组）：
// `RDX = *RDI; RAX = *(RDX + 56)`，目标 `RAX` 经
// `or(shl(zext(trunc(lshr fn, 8) to i56) to i64), 8),
//     zext(trunc fn to i8) to i64)` 位重组后 inttoptr 间接调用。
// RDX 必须标 ConsumedLocal，间接调用精确推断为 1 参 [RDI]。
bool testIndirectCallVtableChainBitReassembledTargetConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vtable-chain-bit-reassembled", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_vtable_chain_bit_reassembled_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *reassembled = nullptr;
  llvm::Value *fn = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    llvm::Value *vtable = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "vtable");
    llvm::Value *targetAddr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 56), "slot.addr");
    fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType), "slot.fn");
    reassembled = createLosslessBitReassembly(
        builder, fn, {{8, 56}, {0, 8}}, "fn.reassembly");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, vtable, "RDX.call_in", 1);
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(reassembled, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(reassembled) == fn,
               "2-segment lossless bit reassembly was not peeled to fn");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "bit-reassembled vtable chain callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->ConsumedLocal,
                 "untouched RSI slot in bit-reassembled chain misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "bit-reassembled vtable chain intermediate RDX not consumed");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "bit-reassembled vtable chain did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after bit-reassembled 2-segment "
                   "vtable chain test");
}

// 正例 2：3 段嵌套 or 重组 `i8 + i8@8 + i48@16`，且中间 vtable 自身也被
// `i32 + i32@32` 重组；仍必须标 RDX=ConsumedLocal 并推断 1 参 [RDI]。
bool testIndirectCallVtableChainMultiSegmentBitReassemblyConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vtable-chain-multi-bit-reassembled", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_vtable_chain_multi_bit_reassembled_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *reassembledVtable = nullptr;
  llvm::Value *vtableLoad = nullptr;
  llvm::Value *reassembledFn = nullptr;
  llvm::Value *fn = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    vtableLoad = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "vtable");
    reassembledVtable = createLosslessBitReassembly(
        builder, vtableLoad, {{32, 32}, {0, 32}}, "vtable.reassembly");
    llvm::Value *targetAddr = builder.CreateAdd(
        reassembledVtable, llvm::ConstantInt::get(i64Type, 56), "slot.addr");
    fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType), "slot.fn");
    reassembledFn = createLosslessBitReassembly(
        builder, fn, {{16, 48}, {8, 8}, {0, 8}}, "fn.reassembly");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, reassembledVtable, "RDX.call_in", 1);
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(reassembledFn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(reassembledVtable) ==
                   vtableLoad,
               "i32+i32@32 vtable reassembly was not peeled");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(reassembledFn) == fn,
               "3-segment nested fn reassembly was not peeled");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "multi-segment bit-reassembled chain callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->ConsumedLocal,
                 "untouched RSI in multi-segment chain misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "reassembled vtable intermediate RDX was not consumed");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "multi-segment bit-reassembled chain did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after multi-segment bit-reassembled "
                   "vtable chain test");
}

// 负例 1（有损缺位重组）：`or(shl(zext(trunc(lshr fn, 16) to i48), 16),
// zext(trunc fn to i8))` 漏掉 bits [8:16)，绝不是恒等重组，绝不剥离。
bool testLossyBitReassemblyNotPeeledOrConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-lossy-bit-reassembly", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_lossy_bit_reassembly_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *lossy = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    llvm::Value *vtable = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "vtable");
    llvm::Value *targetAddr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 56), "slot.addr");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType), "slot.fn");
    llvm::Value *high = createLosslessBitSegment(builder, fn, 16, 48, "fn.hi");
    llvm::Value *low = createLosslessBitSegment(builder, fn, 0, 8, "fn.lo");
    lossy = builder.CreateOr(high, low, "lossy.reassembly");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, vtable, "RDX.call_in", 1);
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(lossy, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(lossy) == nullptr,
               "lossy missing-bit reassembly was wrongly peeled");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "lossy-reassembly callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "lossy-reassembly vtable RDX was wrongly consumed");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "lossy-reassembly indirect call did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after lossy bit-reassembly test");
}

// 负例 2（混合不同源值）：高段来自 fn1，低段来自 fn2，绝不剥离。
bool testMixedSourceBitReassemblyNotPeeledOrConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-mixed-source-bit-reassembly", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_mixed_source_bit_reassembly_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *mixed = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    llvm::Value *vtable = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "vtable");
    llvm::Value *slot1Addr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 56), "slot1.addr");
    llvm::Value *fn1 = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(slot1Addr, ptrType), "fn1");
    llvm::Value *slot2Addr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 64), "slot2.addr");
    llvm::Value *fn2 = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(slot2Addr, ptrType), "fn2");
    llvm::Value *high = createLosslessBitSegment(builder, fn1, 8, 56, "fn1.hi");
    llvm::Value *low = createLosslessBitSegment(builder, fn2, 0, 8, "fn2.lo");
    mixed = builder.CreateOr(high, low, "mixed.reassembly");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, vtable, "RDX.call_in", 1);
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(mixed, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(mixed) == nullptr,
               "mixed-source bit reassembly was wrongly peeled");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "mixed-source callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "mixed-source vtable RDX was wrongly consumed");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "mixed-source indirect call did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after mixed-source bit-reassembly "
                   "test");
}

// 负例 3（单层结构体回调）：`fn = *(RDI + 56)` 经位重组后间接调用。
// 虽然位重组可无损剥离到单层 load，但 2..4 层 vcall 护栏必须拒绝，不得误
// 识别为多级 vcall（否则会凭 RDI call_in前缀凭空推断 [RDI]）。
bool testSingleLevelBitReassembledCallbackNotVcall() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-single-level-bit-reassembled-callback", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_single_level_bit_reassembled_callback_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *reassembled = nullptr;
  llvm::Value *fn = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    (void)entryRsi;
    (void)notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");

    llvm::Value *callbackAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 56), "callback.addr");
    fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(callbackAddr, ptrType), "callback.fn");
    reassembled = createLosslessBitReassembly(
        builder, fn, {{8, 56}, {0, 8}}, "callback.reassembly");
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(reassembled, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(reassembled) == fn,
               "single-level callback lossless reassembly was not peeled");
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "single-level bit-reassembled callsite evidence missing");

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt == indirectInputs.end() ||
                   indirectIt->second.empty(),
               "single-level bit-reassembled callback was misidentified as "
               "multi-level vcall");
  return ok && verifyOk(
                   module,
                   "module failed verifier after single-level bit-reassembled "
                   "callback test");
}

// M1 回归负例：槽位 RDX 的值是 `zext(trunc(%S to i32) to i64)`，而间接调用
// 目标由 `inttoptr(%S)` 或 `inttoptr(bitReassembly(%S))` 构造。截断丢失高
// 32 位，绝不能把 `zext(trunc(%S))` 当成恒等于 `%S`；RDX 不得标
// ConsumedLocal，间接调用也不得裁掉 RDX 实参。
bool testLossyZextTruncSlotTargetNotConsumedLocal() {
  bool ok = true;
  struct LossySlotCase {
    bool SignedExt;
    bool ReassembledTarget;
  };
  const LossySlotCase cases[] = {
      {false, false}, {false, true}, {true, false}, {true, true}};
  for (const LossySlotCase &testCase : cases) {
    const bool signedExt = testCase.SignedExt;
    const bool reassembledTarget = testCase.ReassembledTarget;
    const char *lossyLabel = signedExt ? "sext(trunc(%S))" : "zext(trunc(%S))";
    llvm::LLVMContext context;
    const std::string moduleName =
        std::string("local-ssa-lossy-") + (signedExt ? "sext" : "zext") +
        "-trunc" +
        (reassembledTarget ? "-bit-reassembled-target" : "-target");
    llvm::Module module(moduleName, context);
    module.setDataLayout("e-p:64:64");
    attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
    llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    llvm::Type *ptrType = llvm::PointerType::get(context, 0);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
    llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
    llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

    const std::string callerName =
        std::string("local_ssa_lossy_") + (signedExt ? "sext" : "zext") +
        (reassembledTarget ? "_reassembled_caller" : "_caller");
    llvm::Function *caller = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        callerName, module);
    llvm::CallInst *indirectCall = nullptr;
    {
      llvm::IRBuilder<> builder(
          llvm::BasicBlock::Create(context, "entry", caller));
      llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
          i64Type, 64, 0, nullptr, "RDI.entry");
      llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
          i64Type, 64, 0, nullptr, "RSI.entry");

      llvm::Value *slotAddr = builder.CreateAdd(
          entryRdi, llvm::ConstantInt::get(i64Type, 8), "fn.slot.addr");
      llvm::Value *fn = builder.CreateLoad(
          i64Type, builder.CreateIntToPtr(slotAddr, ptrType), "slot.fn");
      llvm::Value *truncated =
          builder.CreateTrunc(fn, i32Type, "fn.trunc");
      llvm::Value *lossy =
          signedExt ? builder.CreateSExt(truncated, i64Type, "fn.sext")
                    : builder.CreateZExt(truncated, i64Type, "fn.zext");
      llvm::Value *callTarget = fn;
      if (reassembledTarget) {
        callTarget = createLosslessBitReassembly(
            builder, fn, {{32, 32}, {0, 32}}, "fn.reassembly");
      }

      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
          i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
          i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
          i64Type, 64, 0, lossy, "RDX.call_in", 1);
      indirectCall = builder.CreateCall(
          voidType, builder.CreateIntToPtr(callTarget, ptrType));
      notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
      builder.CreateRetVoid();
    }

    std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
    slots.push_back(makeTestEvidenceRegSlot("RDI"));
    slots.push_back(makeTestEvidenceRegSlot("RSI"));
    slots.push_back(makeTestEvidenceRegSlot("RDX"));
    notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
    options.EvidenceSlots = &slots;
    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    notdec::bin2llvm::AbiFacts abi =
        notdec::bin2llvm::collectAbiFacts(module, units);
    std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
        notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                  abi, options);

    using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
    const std::string slotLabel =
        std::string("lossy ") + lossyLabel +
        (reassembledTarget ? " (bit-reassembled target)" : "");
    const auto *evidence =
        findLocalSsaCallsiteEvidence(callsites, indirectCall);
    ok &= expect(evidence != nullptr && evidence->Indirect,
                 (slotLabel + " callsite evidence missing").c_str());
    if (evidence != nullptr) {
      const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
      ok &= expect(
          rdxSlot != nullptr && rdxSlot->Origin == Origin::LocalDefinition &&
              !rdxSlot->ConsumedLocal,
          (slotLabel + " RDX slot was wrongly ConsumedLocal").c_str());
    }

    std::map<const llvm::CallBase *,
             std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
        indirectInputs;
    notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
    auto indirectIt = indirectInputs.find(indirectCall);
    ok &= expect(indirectIt != indirectInputs.end() &&
                     indirectIt->second.size() == 3 &&
                     indirectIt->second[0].UnitName == "RDI" &&
                     indirectIt->second[1].UnitName == "RSI" &&
                     indirectIt->second[2].UnitName == "RDX",
                 (slotLabel + " indirect call dropped arguments").c_str());
    const std::string verifierLabel =
        slotLabel + " verifier check";
    ok &= verifyOk(module, verifierLabel.c_str());
  }
  return ok;
}

// M2 回归：位宽上下界与各类非法 bit-reassembly 形态都必须保守返回 nullptr；
// 连续 and 掩码与 shl(lshr(src, k), k) 正例必须准确剥回 src。
bool testPeelLosslessBitReassemblyBoundsAndLeaves() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-peel-bit-reassembly-bounds", context);
  module.setDataLayout("e-p:64:64");
  llvm::Type *i1Type = llvm::Type::getInt1Ty(context);
  llvm::Type *i16Type = llvm::IntegerType::get(context, 16);
  llvm::Type *i56Type = llvm::IntegerType::get(context, 56);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i1024Type = llvm::IntegerType::get(context, 1024);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  llvm::FunctionType *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context),
      {i64Type, i1Type, i1024Type, ptrType, doubleType}, false);
  llvm::Function *function = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "peel_bit_reassembly_bounds_caller", module);
  llvm::IRBuilder<> builder(
      llvm::BasicBlock::Create(context, "entry", function));
  llvm::Value *src = function->getArg(0);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(
                   function->getArg(1)) == nullptr,
               "i1 bit-reassembly value was not rejected");
  llvm::Value *wide = function->getArg(2);
  llvm::Value *wideLow = createLosslessBitSegment(
      builder, wide, 0, 512, "wide.lo");
  llvm::Value *wideHigh = createLosslessBitSegment(
      builder, wide, 512, 512, "wide.hi");
  llvm::Value *wideTree = builder.CreateOr(wideLow, wideHigh, "wide.tree");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(wideTree) == nullptr,
               "i1024 lossless-looking reassembly bypassed 512-bit cap");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(
                   function->getArg(3)) == nullptr,
               "non-integer pointer bit-reassembly value was not rejected");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(
                   function->getArg(4)) == nullptr,
               "non-integer double bit-reassembly value was not rejected");

  llvm::Value *ashr = builder.CreateAShr(
      src, llvm::ConstantInt::get(i64Type, 8), "ashr8");
  llvm::Value *ashrTrunc = builder.CreateTrunc(ashr, i56Type, "ashr.trunc");
  llvm::Value *ashrExt = builder.CreateZExt(ashrTrunc, i64Type, "ashr.zext");
  llvm::Value *ashrHigh = builder.CreateShl(
      ashrExt, llvm::ConstantInt::get(i64Type, 8), "ashr.shl");
  llvm::Value *ashrLow = createLosslessBitSegment(
      builder, src, 0, 8, "ashr.lo");
  llvm::Value *ashrTree = builder.CreateOr(ashrHigh, ashrLow, "ashr.tree");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(ashrTree) == nullptr,
               "ashr reassembly was wrongly peeled");

  llvm::Value *badShiftHigh = createLosslessBitSegment(
      builder, src, 64, 8, "badshift.hi");
  llvm::Value *badShiftLow = createLosslessBitSegment(
      builder, src, 0, 8, "badshift.lo");
  llvm::Value *badShiftTree = builder.CreateOr(
      badShiftHigh, badShiftLow, "badshift.tree");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(badShiftTree) ==
                   nullptr,
               "shift >= width reassembly was wrongly peeled");

  llvm::Value *overlapTree = createLosslessBitReassembly(
      builder, src, {{8, 56}, {0, 60}}, "overlap");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(overlapTree) ==
                   nullptr,
               "overlapping bit-segment reassembly was wrongly peeled");

  llvm::Value *andBadLow = builder.CreateAnd(
      src, builder.getInt64(0x00FF00FF00FF00FFULL), "and.bad.low");
  llvm::Value *andBadHigh = builder.CreateAnd(
      src, builder.getInt64(0xFF00FF00FF00FF00ULL), "and.bad.high");
  llvm::Value *andHigh = builder.CreateAnd(
      src, builder.getInt64(0xFFFFFFFF00000000ULL), "and.high");
  llvm::Value *andBadTree =
      builder.CreateOr(andBadLow, andBadHigh, "and.bad.tree");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(andBadTree) ==
                   nullptr,
               "complementary non-contiguous and masks were wrongly peeled");

  llvm::Value *andLow = builder.CreateAnd(
      src, builder.getInt64(0x00000000FFFFFFFFULL), "and.low");
  llvm::Value *andGoodTree =
      builder.CreateOr(andLow, andHigh, "and.good.tree");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(andGoodTree) == src,
               "contiguous and-mask reassembly was not peeled to src");

  llvm::Value *topLshr =
      builder.CreateLShr(src, llvm::ConstantInt::get(i64Type, 16), "top.lshr");
  llvm::Value *topShl = builder.CreateShl(
      topLshr, llvm::ConstantInt::get(i64Type, 16), "top.shl");
  llvm::Value *lowTrunc = builder.CreateTrunc(src, i16Type, "low.trunc");
  llvm::Value *lowExt = builder.CreateZExt(lowTrunc, i64Type, "low.zext");
  llvm::Value *shiftTree = builder.CreateOr(topShl, lowExt, "shift.tree");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(shiftTree) == src,
               "shl(lshr(src, k), k) reassembly was not peeled to src");

  builder.CreateRetVoid();
  return ok &&
         verifyOk(module,
                  "module failed verifier after peel lossless-bit bounds test");
}

// m2 正例：slot0（RDI）的 call_in 源值是本地非 Entry/CallOut 值（从全局
// 指针 load 得到的 %localObj）再经位重组。链回溯只能通过 slot0Values 中
// 剥离位重组后的 %localObj 命中，不能走 parseNativeRegisterBoundary 的
// Entry/CallOut 兜底分支，仍必须识别 vtable 中间指针 RDX 为 ConsumedLocal。
bool testIndirectCallVtableChainSlot0BitReassembledConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vtable-chain-slot0-local-bit-reassembled",
                      context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *localObjectSlot = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "slot0_local_object");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_vtable_chain_slot0_reassembled_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *localObj = nullptr;
  llvm::Value *reassembledRdi = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    // Local non-Entry/CallOut source: %localObj is a plain load, so the vtable
    // chain can only hit slot0Values after peeling the bit-reassembly wrapper.
    localObj = builder.CreateLoad(i64Type, localObjectSlot, "local.obj");
    reassembledRdi = createLosslessBitReassembly(
        builder, localObj, {{32, 32}, {0, 32}}, "rdi.reassembly");
    llvm::Value *vtable = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(localObj, ptrType), "vtable");
    llvm::Value *targetAddr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 56), "slot.addr");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType), "slot.fn");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, reassembledRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, vtable, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(llvm::isa<llvm::LoadInst>(localObj),
               "slot0 local object source was not a local load");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(reassembledRdi) ==
                   localObj,
               "slot0 RDI reassembly was not peeled to local object load");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "slot0 bit-reassembled vtable chain callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::LocalDefinition &&
                     !rdiSlot->ConsumedLocal,
                 "slot0 local RDI slot in bit-reassembled chain misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->ConsumedLocal,
                 "untouched RSI slot in slot0-reassembled chain misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "vtable chain intermediate RDX was not ConsumedLocal when "
                 "slot0 RDI call_in was bit-reassembled");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "slot0-reassembled vtable chain did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after slot0-local reassembled "
                   "vtable chain test");
}

// M1 正例 A：调用槽 RCX 的 call_in.Value 直接是裸目标函数地址 %fn（非
// vtable 链中间值，不走 collectIndirectCallTargetChainIntermediates），而
// 间接 call 目标是 inttoptr(bitReassembly(%fn))。RCX 槽的 ExplicitCopy
// 为真，跳过 valueConsumedBeforeCall；位重组树用 and/or 掩码叶构造，使
// worklist 无法从 %fn 沿 CastInst/可剥离位重组节点爬到目标，ConsumedLocal
// 只能来自 valueUsedAsIndirectCallTarget 的直接根值比较，且尾部裁剪不得把
// RCX 纳入推断实参。
bool testIndirectCallBitReassembledBareTargetSlotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-bare-target-bit-reassembled-slot", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RCX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createRegisterGlobal(module, "RAX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_bare_target_bit_reassembled_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *fn = nullptr;
  llvm::Value *reassembledFn = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    fn = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rax,
        i64Type, 64, 0, nullptr, "RAX.entry");
    llvm::Value *localRdi = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 8), "local.rdi");
    llvm::Value *fnLow = builder.CreateAnd(
        fn, llvm::ConstantInt::get(i64Type, 0x00000000FFFFFFFFULL),
        "fn.reassembly.low");
    llvm::Value *fnHigh = builder.CreateAnd(
        fn, llvm::ConstantInt::get(i64Type, 0xFFFFFFFF00000000ULL),
        "fn.reassembly.high");
    reassembledFn =
        builder.CreateOr(fnLow, fnHigh, "fn.reassembly");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, localRdi, "RDI.call_in", 1);
    // Entry RAX copied into RCX: bare function address, not a chain load.
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i64Type, 64, 0, fn, "RCX.call_in", 1);
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(reassembledFn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(reassembledFn) ==
                   fn,
               "bare target bit reassembly was not peeled to fn");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "bare target bit-reassembled callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::LocalDefinition &&
                     !rdiSlot->ConsumedLocal,
                 "bare target local RDI slot misclassified");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     rcxSlot->ExplicitCopy && rcxSlot->ConsumedLocal,
                 "bare target RCX slot was not marked ConsumedLocal via "
                 "valueUsedAsIndirectCallTarget");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "bare target consumed RCX slot leaked into inferred arguments");
  return ok && verifyOk(
                   module,
                   "module failed verifier after bare target bit-reassembled "
                   "slot test");
}

// M1 正例 B：RDI/RSI 都只是从入口透传、未本地写（localDefinitionPrefix
// 没有本地定义前缀可用），间接调用目标是两层 vtable load 且 receiver 与
// 函数指针均经位重组包装。只能由 inferTwoLevelVcallIntegerPrefix 匹配
// 位重组剥离后的 receiver，并在 CallerInput 护栏下精确推断 [RDI]。
bool testIndirectCallTwoLevelVcallBitReassembledReceiverInferredFromEntry() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-two-level-vcall-entry-receiver-reassembled",
                      context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_two_level_vcall_entry_receiver_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  llvm::Value *entryRdi = nullptr;
  llvm::Value *reassembledReceiver = nullptr;
  llvm::Value *fn = nullptr;
  llvm::Value *reassembledFn = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    reassembledReceiver = createLosslessBitReassembly(
        builder, entryRdi, {{32, 32}, {0, 32}}, "receiver.reassembly");
    llvm::Value *vtable = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(reassembledReceiver, ptrType),
        "vtable");
    llvm::Value *targetAddr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 56), "slot.addr");
    fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType), "slot.fn");
    reassembledFn = createLosslessBitReassembly(
        builder, fn, {{8, 56}, {0, 8}}, "fn.reassembly");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(reassembledFn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(
                   reassembledReceiver) == entryRdi,
               "vcall receiver reassembly was not peeled to RDI entry");
  ok &= expect(notdec::bin2llvm::peelLosslessBitReassembly(reassembledFn) ==
                   fn,
               "vcall target reassembly was not peeled to fn");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "two-level vcall receiver callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::ForwardedEntry &&
                     !rdiSlot->ExplicitCopy && rdiSlot->CallerInput,
                 "entry RDI receiver slot in two-level vcall misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->ExplicitCopy,
                 "untouched RSI slot in two-level vcall misclassified");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "two-level bit-reassembled vcall receiver did not infer [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after two-level "
                   "bit-reassembled vcall receiver test");
}

// 正例 3（模拟 FUN_46b990）：兄弟去虚化目标 + 支配 eq/ne 比较。
// `RDX = *(vtable + 328); cmp RDX, *(got); jne call_rdx; ... call *RAX`。
// 在 `call *RAX` 处 RDX 残留第一次去虚化的目标指针，且被支配 eq/ne cmp 使用、
// 同时消费为另一条间接调用 `call *RDX` 的目标，因此必须标 ConsumedLocal，
// 绝不拉入未写的 RSI。
bool testSiblingDevirtTargetWithDominatingEqNeCmpMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-sibling-devirt-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_sibling_devirt_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *slowBlock =
      llvm::BasicBlock::Create(context, "slow", caller);
  llvm::BasicBlock *equalBlock =
      llvm::BasicBlock::Create(context, "equal", caller);
  llvm::CallInst *slowCall = nullptr;
  llvm::CallInst *equalCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    // RDX = *(vtable + 328) = *(RDI + 328)，与 [rip+GOT]（普通 load）比较。
    llvm::Value *vtableSlotAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 328), "vtable.slot.addr");
    llvm::Value *fnPtr = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(vtableSlotAddr, ptrType),
        "devirt.fn");
    llvm::Value *gotAddr = builder.CreateIntToPtr(
        llvm::ConstantInt::get(i64Type, 0x403ff0), ptrType);
    llvm::Value *gotLoad = builder.CreateLoad(i64Type, gotAddr, "got.load");
    llvm::Value *cmp =
        builder.CreateICmpNE(fnPtr, gotLoad, "devirt.cmp");
    builder.CreateCondBr(cmp, slowBlock, equalBlock);

    builder.SetInsertPoint(slowBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, fnPtr, "RDX.call_in.slow", 2);
    slowCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fnPtr, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*slowCall, 2);
    builder.CreateRetVoid();

    builder.SetInsertPoint(equalBlock);
    // 相等分支做第二次去虚化并 `call *RAX`；RDX 仍残留 fnPtr。
    llvm::Value *secondSlotAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 320),
        "second.slot.addr");
    llvm::Value *secondFn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(secondSlotAddr, ptrType),
        "second.fn");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, fnPtr, "RDX.call_in", 1);
    equalCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(secondFn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*equalCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(slowCall != nullptr && equalCall != nullptr,
               "sibling devirt calls were not created");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, equalCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "sibling devirt callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->ConsumedLocal,
                 "untouched RSI in sibling devirt was misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "sibling devirt residual RDX was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(equalCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "sibling devirt call *RAX did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after sibling devirt consumed test");
}

// 负例 1：普通数据参数先比较再传参 `if (x != 0) call *RAX(RDI, RSI, RDX=x)`。
// RDX 未作为任何间接调用目标、也不在 `call *RAX` 加载链上，不得标
// ConsumedLocal，仍保留 3 参。
bool testOrdinaryComparedArgumentNotMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-compared-arg-not-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *targetSlot = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "ordinary_arg_indirect_target");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_compared_arg_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");

    llvm::Value *x = builder.CreateAdd(
        entryRdx, llvm::ConstantInt::get(i64Type, 1), "arg.x");
    llvm::Value *cmp =
        builder.CreateICmpNE(x, llvm::ConstantInt::get(i64Type, 0),
                             "x.nonzero");
    builder.CreateCondBr(cmp, callBlock, skipBlock);

    builder.SetInsertPoint(callBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, x, "RDX.call_in", 1);
    llvm::Value *target =
        builder.CreateLoad(i64Type, targetSlot, "call.target");
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(target, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();

    builder.SetInsertPoint(skipBlock);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "compared-argument callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "ordinary compared argument RDX was wrongly ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "ordinary compared argument did not infer [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after compared argument test");
}

// 负例 2：非尾部已消费槽。RDX 是 vtable 链中间指针（ConsumedLocal），但
// 后面还有未消费的 RCX=42，不能截断非尾部，仍保留至 RCX。
bool testConsumedLocalChainIntermediateBeforeUnconsumedTailNotTruncated() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-consumed-chain-before-unconsumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_consumed_chain_tail_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    // RDX = *RDI; RAX = *(RDX + 88); RCX = 42; call *RAX.
    llvm::Value *vtable = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "vtable");
    llvm::Value *targetAddr = builder.CreateAdd(
        vtable, llvm::ConstantInt::get(i64Type, 88), "slot.addr");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType), "slot.fn");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, vtable, "RDX.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 42), "RCX.call_in",
        1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "consumed-chain tail callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "chain intermediate RDX was not marked ConsumedLocal");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "unconsumed RCX tail was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX" &&
                   indirectIt->second[3].UnitName == "RCX",
               "consumed non-tail slot wrongly truncated prefix before RCX");
  return ok && verifyOk(
                   module,
                   "module failed verifier after consumed-tail regression test");
}

// 负例 A：`%tbl = load [%rdi]; %fn = load [%tbl+8]; call *%fn(%rdi, %tbl)`。
// RSI=%tbl 之前只有 RDI（函数输入），不存在未触碰非输入入口间隙，中间表指针
// 护栏必须拦住，RSI 不得标 ConsumedLocal，仍保留 2 参 (RDI, RSI)。
bool testIndirectCallTablePointerArgumentWithNoEntryGapNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-table-arg-no-gap", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_table_arg_no_gap_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    (void)entryRsi;

    // tbl = *RDI; fn = *(tbl + 8); call *fn(RDI, RSI=tbl).
    llvm::Value *tbl = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "tbl");
    llvm::Value *fnSlot = builder.CreateAdd(
        tbl, llvm::ConstantInt::get(i64Type, 8), "fn.slot.addr");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(fnSlot, ptrType), "fn");

    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, tbl, "RSI.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "table-arg callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::ForwardedEntry &&
                     rdiSlot->CallerInput,
                 "table-arg RDI receiver misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::LocalDefinition &&
                     !rsiSlot->ConsumedLocal,
                 "table pointer argument RSI without entry gap was wrongly "
                 "marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 2 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI",
               "table pointer argument did not retain [RDI,RSI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after table-arg no-gap test");
}

// 负例 B：`And`/`LShr` 派生值被比较并用作兄弟间接调用目标，原始局部参数槽
// RDX（保存 base，尚未派生）不得被标 ConsumedLocal。
bool testDerivedAndLshValueSiblingDevirtNotMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-derived-and-lshr-not-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_derived_and_lshr_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *siblingBlock =
      llvm::BasicBlock::Create(context, "sibling", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::CallInst *indirectCall = nullptr;
  llvm::CallInst *siblingCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");

    // RDX 槽保存 base；比较与兄弟间接调用都只消费 LShr/And 派生值。
    llvm::Value *base = builder.CreateAdd(
        entryRdx, llvm::ConstantInt::get(i64Type, 1), "arg.base");
    llvm::Value *shifted = builder.CreateLShr(
        base, llvm::ConstantInt::get(i64Type, 3), "arg.shifted");
    llvm::Value *masked = builder.CreateAnd(
        shifted, llvm::ConstantInt::get(i64Type, 0xff), "arg.masked");
    llvm::Value *gotAddr = builder.CreateIntToPtr(
        llvm::ConstantInt::get(i64Type, 0x403ff0), ptrType);
    llvm::Value *gotLoad = builder.CreateLoad(i64Type, gotAddr, "got.load");
    llvm::Value *cmp =
        builder.CreateICmpNE(masked, gotLoad, "derived.cmp");
    builder.CreateCondBr(cmp, siblingBlock, callBlock);

    builder.SetInsertPoint(siblingBlock);
    siblingCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(masked, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*siblingCall, 2);
    builder.CreateRetVoid();

    builder.SetInsertPoint(callBlock);
    llvm::Value *fnSlotAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 16), "fn.slot.addr");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(fnSlotAddr, ptrType), "fn");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, base, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(indirectCall != nullptr && siblingCall != nullptr,
               "derived And/LShr calls were not created");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "derived And/LShr callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "original RDX slot was marked ConsumedLocal via derived "
                 "And/LShr value");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "derived And/LShr did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after derived And/LShr test");
}

// 负例 C：判空比较 `icmp eq %p, 0` + 兄弟间接调用 `call *%p`。对端是 0/null，
// 不构成去虚化地址比较，p 不得标 ConsumedLocal。
bool testNullCompareWithSiblingIndirectCallNotMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-null-cmp-not-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_null_cmp_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *siblingBlock =
      llvm::BasicBlock::Create(context, "sibling", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::CallInst *indirectCall = nullptr;
  llvm::CallInst *siblingCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");

    llvm::Value *p = builder.CreateAdd(
        entryRdx, llvm::ConstantInt::get(i64Type, 8), "arg.p");
    llvm::Value *nullCmp = builder.CreateICmpEQ(
        p, llvm::ConstantInt::get(i64Type, 0), "p.null");
    builder.CreateCondBr(nullCmp, siblingBlock, callBlock);

    builder.SetInsertPoint(siblingBlock);
    siblingCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(p, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*siblingCall, 2);
    builder.CreateRetVoid();

    builder.SetInsertPoint(callBlock);
    llvm::Value *fnSlotAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 16), "fn.slot.addr");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(fnSlotAddr, ptrType), "fn");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, p, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(indirectCall != nullptr && siblingCall != nullptr,
               "null-compare calls were not created");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "null-compare callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "null-compared p was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "null-compared p did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after null-compare test");
}

// 负例 D1：1 层回调 `*(rdi+8)`，调用目标加载链没有中间指针。RDX 保存该回调
// 但只是普通实参，不得被链中间指针护栏误标 ConsumedLocal。
bool testSingleLevelCallbackNotMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-single-level-callback-not-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_single_level_callback_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");

    // RDX = *(RDI + 8) 是单层回调指针；调用目标也是单层加载，无中间指针。
    llvm::Value *callbackAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 8), "callback.addr");
    llvm::Value *callback = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(callbackAddr, ptrType), "callback");
    llvm::Value *targetAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 16), "call.target.addr");
    llvm::Value *target = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(targetAddr, ptrType),
        "call.target");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, callback, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(target, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "single-level callback callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "single-level callback RDX was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "single-level callback did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after single-level callback test");
}

// 负例 D2：比较不支配调用点。RDX 被比较并与兄弟间接调用目标复用，但比较在
// 兄弟分支中，不支配当前调用点，不得标 ConsumedLocal。
bool testNonDominatingCompareNotMarkedConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-non-dominating-compare-not-consumed", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");

  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_non_dominating_compare_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *compareBlock =
      llvm::BasicBlock::Create(context, "compare", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::CallInst *indirectCall = nullptr;
  llvm::CallInst *siblingCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");

    llvm::Value *fnPtrAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 328), "devirt.slot.addr");
    llvm::Value *fnPtr = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(fnPtrAddr, ptrType), "devirt.fn");
    llvm::Value *branchCmp = builder.CreateICmpNE(
        entryRdx, llvm::ConstantInt::get(i64Type, 0), "branch.cond");
    builder.CreateCondBr(branchCmp, compareBlock, callBlock);

    builder.SetInsertPoint(compareBlock);
    llvm::Value *gotAddr = builder.CreateIntToPtr(
        llvm::ConstantInt::get(i64Type, 0x403ff0), ptrType);
    llvm::Value *gotLoad = builder.CreateLoad(i64Type, gotAddr, "got.load");
    llvm::Value *devirtCmp =
        builder.CreateICmpNE(fnPtr, gotLoad, "non_dominating.cmp");
    siblingCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(fnPtr, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*siblingCall, 2);
    (void)devirtCmp;
    builder.CreateRetVoid();

    builder.SetInsertPoint(callBlock);
    llvm::Value *secondAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 320), "second.slot.addr");
    llvm::Value *secondFn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(secondAddr, ptrType), "second.fn");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, fnPtr, "RDX.call_in", 1);
    indirectCall = builder.CreateCall(
        voidType, builder.CreateIntToPtr(secondFn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  ok &= expect(indirectCall != nullptr && siblingCall != nullptr,
               "non-dominating compare calls were not created");
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "non-dominating compare callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "RDX was wrongly marked ConsumedLocal when compare does not "
                 "dominate the call");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "non-dominating compare did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after non-dominating compare test");
}

// 决策项 1 B1 测试夹具：入口分派两臂，两臂分别经 `icmp eq 0`（或负例的
// `icmp ne 0` 真分支）守卫进入 merge；merge 里的 RDX PHI 只传给边界
// call_in/exit，RDI 经入口指针使用成为 CallerInput，RSI 未触碰。
llvm::CallInst *buildDeadZeroPhiCrossGapModule(llvm::LLVMContext &context,
                                               llvm::Module &module,
                                               bool negativeGuardedArm,
                                               bool storePhi = false,
                                               bool truncateCompare = false) {
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      negativeGuardedArm ? "local_ssa_nonzero_phi_caller"
                         : "local_ssa_dead_zero_phi_caller",
      module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *arm1 = llvm::BasicBlock::Create(context, "arm1", caller);
  llvm::BasicBlock *arm2 = llvm::BasicBlock::Create(context, "arm2", caller);
  llvm::BasicBlock *merge = llvm::BasicBlock::Create(context, "merge", caller);
  llvm::BasicBlock *skip1 = llvm::BasicBlock::Create(context, "skip1", caller);
  llvm::BasicBlock *skip2 = llvm::BasicBlock::Create(context, "skip2", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    (void)entryRsi;
    llvm::Value *obj = builder.CreateIntToPtr(entryRdi, ptrType, "obj");
    llvm::Value *fn = builder.CreateLoad(i64Type, obj, "fn");
    llvm::Value *mpAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 8), "mp.addr");
    llvm::Value *mp = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(mpAddr, ptrType), "mp");
    llvm::Value *mpLenAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 16), "mp_len.addr");
    llvm::Value *mpLen = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(mpLenAddr, ptrType), "mp_len");
    llvm::Value *dispatch = builder.CreateICmpNE(mp, mpLen, "dispatch");
    builder.CreateCondBr(dispatch, arm1, arm2);

    builder.SetInsertPoint(arm1);
    llvm::Value *cmp1;
    if (truncateCompare) {
      // Negative case: `icmp eq i8 (trunc i64 %mp), 0` only proves the low
      // byte is zero, not that `%mp == 0`.
      llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
      llvm::Value *mpLo = builder.CreateTrunc(mp, i8Type, "mp.lo");
      cmp1 = builder.CreateICmpEQ(
          mpLo, llvm::ConstantInt::get(i8Type, 0), "mp.lo.zero");
    } else {
      cmp1 = builder.CreateICmpEQ(
          mp, llvm::ConstantInt::get(i64Type, 0), "mp.zero");
    }
    builder.CreateCondBr(cmp1, merge, skip1);

    builder.SetInsertPoint(arm2);
    llvm::Value *cmp2;
    if (negativeGuardedArm) {
      // Negative case: `icmp ne 0` true branch enters the merge, so the zero
      // path is not proven on this incoming edge.
      cmp2 = builder.CreateICmpNE(
          mpLen, llvm::ConstantInt::get(i64Type, 0), "mp_len.nonzero");
    } else {
      cmp2 = builder.CreateICmpEQ(
          mpLen, llvm::ConstantInt::get(i64Type, 0), "mp_len.zero");
    }
    builder.CreateCondBr(cmp2, merge, skip2);

    builder.SetInsertPoint(skip1);
    builder.CreateRetVoid();
    builder.SetInsertPoint(skip2);
    builder.CreateRetVoid();

    builder.SetInsertPoint(merge);
    llvm::PHINode *zeroPhi = builder.CreatePHI(i64Type, 2, "RDX.phi");
    zeroPhi->addIncoming(mp, arm1);
    zeroPhi->addIncoming(mpLen, arm2);
    if (storePhi) {
      auto *sink = new llvm::GlobalVariable(
          module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
          "dead_zero_phi_store_sink");
      builder.CreateStore(zeroPhi, sink);
    }
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    // RSI has no call_in: it is an untouched entry gap.
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, zeroPhi, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Exit, rdx,
        i64Type, 64, 0, zeroPhi, "RDX.exit");
    builder.CreateRetVoid();
  }
  return indirectCall;
}

enum class CrossGapReuseKind {
  None,
  Store,
  DirectCall,
  CompareStore,
  CtpopStore,
  OtherSlotCallIn,
  SysRegWriteEscape,
  RegisterUserOpEscape
};

// 决策项 1 B2 测试夹具（复刻 avformat_free_context / FUN_3252e0）：
// RDI 指针使用成为 CallerInput，RSI/RDX 未触碰，RCX 为 32 位 load + 高 32 位
// 零扩展；`icmp eq i32 %flag, 0` 条件分支支配间接调用。
llvm::CallInst *
buildCrossGapBranchGuardModule(llvm::LLVMContext &context, llvm::Module &module,
                               CrossGapReuseKind reuse) {
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *pf = createRegisterGlobal(module, "PF", i8Type, 0, 1);
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);
  llvm::GlobalVariable *of = createRegisterGlobal(module, "OF", i8Type, 0, 1);
  llvm::GlobalVariable *sink = nullptr;
  if (reuse == CrossGapReuseKind::Store ||
      reuse == CrossGapReuseKind::CtpopStore) {
    sink = new llvm::GlobalVariable(module, i32Type, false,
                                    llvm::GlobalValue::ExternalLinkage, nullptr,
                                    "cross_gap_store_sink");
  } else if (reuse == CrossGapReuseKind::CompareStore) {
    sink = new llvm::GlobalVariable(module, llvm::Type::getInt8Ty(context),
                                    false,
                                    llvm::GlobalValue::ExternalLinkage, nullptr,
                                    "cross_gap_compare_sink");
  }
  llvm::Function *directSink = nullptr;
  if (reuse == CrossGapReuseKind::DirectCall) {
    directSink = llvm::Function::Create(
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i32Type},
                                false),
        llvm::GlobalValue::ExternalLinkage, "cross_gap_direct_sink", module);
  }
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_cross_gap_branch_guard_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    (void)entryRsi;
    (void)entryRdx;
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "fn");
    llvm::Value *flagAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 16), "flag.addr");
    llvm::Value *flag = builder.CreateLoad(
        i32Type, builder.CreateIntToPtr(flagAddr, ptrType), "flag");
    llvm::Value *cmp = builder.CreateICmpEQ(
        flag, llvm::ConstantInt::get(i32Type, 0), "flag.zero");
    // Real Sleigh test/cmp flag computations:
    //   PF: and 255 -> ctpop.i32 -> trunc i8 -> and 1 -> xor 1
    //   ZF: zext i1 %cmp to i8
    //   OF: ssub.with.overflow(flag, 7) -> extractvalue 1 -> zext i8
    llvm::Value *masked = builder.CreateAnd(
        flag, llvm::ConstantInt::get(i32Type, 255), "flag.and255");
    llvm::Function *ctpop = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::ctpop, {i32Type});
    llvm::Value *ctpopValue =
        builder.CreateCall(ctpop, {masked}, "flag.ctpop");
    if (reuse == CrossGapReuseKind::CtpopStore) {
      builder.CreateStore(ctpopValue, sink);
    }
    llvm::Value *ctpopByte =
        builder.CreateTrunc(ctpopValue, i8Type, "flag.ctpop.byte");
    llvm::Value *parity = builder.CreateAnd(
        ctpopByte, llvm::ConstantInt::get(i8Type, 1), "flag.parity");
    llvm::Value *parityInverted = builder.CreateXor(
        parity, llvm::ConstantInt::get(i8Type, 1), "flag.pf");
    llvm::Value *zeroFlagByte =
        builder.CreateZExt(cmp, i8Type, "flag.zero.byte");
    llvm::Function *ssub = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::ssub_with_overflow, {i32Type});
    llvm::Value *ssubResult = builder.CreateCall(
        ssub, {flag, llvm::ConstantInt::get(i32Type, 7)}, "flag.ssub");
    llvm::Value *overflow =
        builder.CreateExtractValue(ssubResult, {1}, "flag.of");
    llvm::Value *overflowByte =
        builder.CreateZExt(overflow, i8Type, "flag.of.byte");
    if (reuse == CrossGapReuseKind::Store) {
      builder.CreateStore(flag, sink);
    } else if (reuse == CrossGapReuseKind::DirectCall) {
      builder.CreateCall(directSink, {flag});
    } else if (reuse == CrossGapReuseKind::CompareStore) {
      builder.CreateStore(zeroFlagByte, sink);
    } else if (reuse == CrossGapReuseKind::SysRegWriteEscape) {
      llvm::FunctionCallee sysRegWrite = module.getOrInsertFunction(
          "notdec.sysreg.write.i32",
          llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i32Type},
                                  false));
      builder.CreateCall(sysRegWrite, {flag});
    } else if (reuse == CrossGapReuseKind::RegisterUserOpEscape) {
      llvm::FunctionCallee userOp = module.getOrInsertFunction(
          "notdec.register.userop.foo",
          llvm::FunctionType::get(llvm::Type::getVoidTy(context), {i32Type},
                                  false));
      builder.CreateCall(userOp, {flag});
    }
    builder.CreateCondBr(cmp, callBlock, skipBlock);

    builder.SetInsertPoint(callBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    if (reuse == CrossGapReuseKind::OtherSlotCallIn) {
      llvm::Value *wideFlag = builder.CreateZExt(flag, i64Type, "flag.wide");
      notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
          i64Type, 64, 0, wideFlag, "RDX.call_in", 1);
    }
    // RSI has no call_in: it is an untouched entry gap.  RDX is untouched
    // unless OtherSlotCallIn feeds another GPR slot.
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i32Type, 32, 0, flag, "RCX.lo.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i32Type, 32, 32, llvm::ConstantInt::get(i32Type, 0),
        "RCX.hi.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, zf,
        i8Type, 8, 0, zeroFlagByte, "ZF.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, pf,
        i8Type, 8, 0, parityInverted, "PF.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, pf,
        i8Type, 8, 0, parityInverted, "PF.call_out", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallOut, of,
        i8Type, 8, 0, overflowByte, "OF.call_out", 1);
    builder.CreateRetVoid();

    builder.SetInsertPoint(skipBlock);
    builder.CreateRetVoid();
  }
  return indirectCall;
}

// B1 正例（复刻 python PyObject_IsTrue）：两臂均经 `icmp eq 0` 守卫进入的
// 死零 PHI 必须标 ConsumedLocal，间接调用只推断 [RDI]，不拉 RSI/RDX。
bool testIndirectCrossGapDeadZeroPhiConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-dead-zero-phi", context);
  llvm::CallInst *indirectCall = buildDeadZeroPhiCrossGapModule(
      context, module, /*negativeGuardedArm=*/false);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "dead-zero phi callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::ForwardedEntry &&
                     rdiSlot->CallerInput,
                 "dead-zero phi RDI receiver misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->CallerInput && !rsiSlot->ConsumedLocal,
                 "dead-zero phi untouched RSI gap misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "dead-zero phi RDX was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "dead-zero phi indirect call did not infer only [RDI]");
  return ok && verifyOk(module,
                        "module failed verifier after dead-zero phi test");
}

// B1 负例：一条入边不是 `icmp eq 0` 守卫（`icmp ne 0` 真分支进入 merge），
// 不得触发 B1，RDX 不标 ConsumedLocal，保留 [RDI,RSI,RDX]。
bool testIndirectCrossGapNonZeroGuardedPhiNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-nonzero-phi", context);
  llvm::CallInst *indirectCall = buildDeadZeroPhiCrossGapModule(
      context, module, /*negativeGuardedArm=*/true);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "nonzero-guarded phi callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "nonzero-guarded phi RDX was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "nonzero-guarded phi did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after nonzero-guarded phi test");
}

// B2 正例 1（复刻 avformat_free_context / FUN_3252e0）：RCX 为 load i32 +
// 高 32 位零扩展，且被支配 `icmp eq 0` 条件分支守卫消费；默认模式下只推断
// [RDI]，不跨 RSI/RDX 间隙架桥。
bool testIndirectCrossGapBranchGuardLocalConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-branch-guard", context);
  llvm::CallInst *indirectCall = buildCrossGapBranchGuardModule(
      context, module, CrossGapReuseKind::None);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "cross-gap branch-guard callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::ForwardedEntry &&
                     rdiSlot->CallerInput,
                 "cross-gap branch-guard RDI receiver misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     !rsiSlot->CallerInput && !rsiSlot->ConsumedLocal,
                 "cross-gap branch-guard untouched RSI gap misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::ForwardedEntry &&
                     !rdxSlot->CallerInput && !rdxSlot->ConsumedLocal,
                 "cross-gap branch-guard untouched RDX gap misclassified");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     rcxSlot->ConsumedLocal,
                 "cross-gap branch-guard RCX was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "cross-gap branch-guard indirect call did not infer only "
               "[RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after cross-gap branch-guard test");
}

// B2 正例 2（复刻 FUN_5d7030）：RDX 为 load i8 + 零扩展段，经 `icmp eq 6`
// 与 `add -15; icmp ult 2` 支配守卫，兄弟分支另有
// `zext; add -15; and 254; icmp eq 0` 守卫；默认模式不跨 RSI 架桥。
bool testIndirectCrossGapBranchGuardRangeConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-range-guard", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i24Type = llvm::IntegerType::get(context, 24);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *zf = createRegisterGlobal(module, "ZF", i8Type, 0, 1);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_range_guard_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *guardBlock =
      llvm::BasicBlock::Create(context, "guard", caller);
  llvm::BasicBlock *siblingBlock =
      llvm::BasicBlock::Create(context, "sibling", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::BasicBlock *skipGuard =
      llvm::BasicBlock::Create(context, "skip_guard", caller);
  llvm::BasicBlock *skipSibling =
      llvm::BasicBlock::Create(context, "skip_sibling", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    (void)entryRsi;
    (void)entryRdx;
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "fn");
    llvm::Value *tagAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 24), "tag.addr");
    llvm::Value *tag = builder.CreateLoad(
        i8Type, builder.CreateIntToPtr(tagAddr, ptrType), "tag");
    llvm::Value *zextTag = builder.CreateZExt(tag, i32Type, "tag.zext");
    llvm::Value *eq6 = builder.CreateICmpEQ(
        zextTag, llvm::ConstantInt::get(i32Type, 6), "tag.eq6");
    builder.CreateCondBr(eq6, guardBlock, siblingBlock);

    // Branch guard: add -15; icmp ult 2.
    builder.SetInsertPoint(guardBlock);
    llvm::Value *adjusted = builder.CreateAdd(
        zextTag, llvm::ConstantInt::get(i32Type, static_cast<uint32_t>(-15)),
        "tag.adjusted");
    llvm::Value *lt2 = builder.CreateICmpULT(
        adjusted, llvm::ConstantInt::get(i32Type, 2), "tag.lt2");
    llvm::Value *guardZfByte =
        builder.CreateZExt(lt2, i8Type, "tag.lt2.byte");
    builder.CreateCondBr(lt2, callBlock, skipGuard);

    // Sibling reuse: zext; add -15; and 254; icmp eq 0.
    builder.SetInsertPoint(siblingBlock);
    llvm::Value *sibZext = builder.CreateZExt(tag, i32Type, "sib.zext");
    llvm::Value *sibAdjusted = builder.CreateAdd(
        sibZext, llvm::ConstantInt::get(i32Type, static_cast<uint32_t>(-15)),
        "sib.adjusted");
    llvm::Value *sibMasked = builder.CreateAnd(
        sibAdjusted, llvm::ConstantInt::get(i32Type, 254), "sib.masked");
    llvm::Value *sibEq0 = builder.CreateICmpEQ(
        sibMasked, llvm::ConstantInt::get(i32Type, 0), "sib.eq0");
    llvm::Value *sibZfByte =
        builder.CreateZExt(sibEq0, i8Type, "sib.eq0.byte");
    builder.CreateCondBr(sibEq0, callBlock, skipSibling);

    builder.SetInsertPoint(skipGuard);
    builder.CreateRetVoid();
    builder.SetInsertPoint(skipSibling);
    builder.CreateRetVoid();

    builder.SetInsertPoint(callBlock);
    llvm::PHINode *flagPhi = builder.CreatePHI(i8Type, 2, "tag.zf.phi");
    flagPhi->addIncoming(guardZfByte, guardBlock);
    flagPhi->addIncoming(sibZfByte, siblingBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    // RSI has no call_in: untouched entry gap.
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i8Type, 8, 0, tag, "RDX.lo.call_in", 1);
    llvm::Value *midZero = builder.CreateLShr(
        builder.CreateZExt(tag, i24Type, "tag.mid.zext"),
        llvm::ConstantInt::get(i24Type, 8), "tag.mid.zero");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i24Type, 24, 8, midZero, "RDX.mid.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i32Type, 32, 32, llvm::ConstantInt::get(i32Type, 0),
        "RDX.hi.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, zf,
        i8Type, 8, 0, flagPhi, "ZF.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "cross-gap range-guard callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "cross-gap range-guard RDX was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "cross-gap range-guard indirect call did not infer only "
               "[RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after cross-gap range-guard test");
}

// B2 负例 1：`sound = true` 必须关闭 B2，仍保留跨间隙前缀
// [RDI,RSI,RDX,RCX]。
bool testIndirectCrossGapBranchGuardDisabledInSoundMode() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-sound", context);
  llvm::CallInst *indirectCall = buildCrossGapBranchGuardModule(
      context, module, CrossGapReuseKind::None);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  options.Sound = true;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "sound-mode cross-gap callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "sound=true did not disable B2 for RCX");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX" &&
                   indirectIt->second[3].UnitName == "RCX",
               "sound=true did not retain [RDI,RSI,RDX,RCX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after sound-mode guard test");
}

// B2 负例 2：无未触碰 gap（RSI 也是 CallerInput），RDX 虽经支配 `icmp` 守卫
// 消费也不得触发 B2，保留真实参数 [RDI,RSI,RDX]。
bool testIndirectCrossGapBranchGuardNoGapNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-no-gap", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *rsiSink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "no_gap_rsi_sink");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_no_gap_branch_guard_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "fn");
    // RSI is also a real caller input: no untouched gap before RDX.
    llvm::Value *rsiUse = builder.CreateAdd(
        entryRsi, llvm::ConstantInt::get(i64Type, 1), "rsi.use");
    builder.CreateStore(rsiUse, rsiSink);
    llvm::Value *xAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 16), "x.addr");
    llvm::Value *x = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(xAddr, ptrType), "x");
    llvm::Value *cmp =
        builder.CreateICmpEQ(x, llvm::ConstantInt::get(i64Type, 0), "x.zero");
    builder.CreateCondBr(cmp, callBlock, skipBlock);

    builder.SetInsertPoint(callBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, entryRsi, "RSI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, x, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();

    builder.SetInsertPoint(skipBlock);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "no-gap branch-guard callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::ForwardedEntry &&
                     rsiSlot->CallerInput,
                 "no-gap RSI caller input misclassified");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "no-gap RDX branch-guard value was wrongly ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "no-gap branch-guard did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after no-gap branch-guard test");
}

// B2 负例 3a：RCX 被支配 `icmp eq 0` 守卫消费，但还被 store 写入内存，
// 存在其他语义复用，不得触发 B2。
bool testIndirectCrossGapBranchGuardWithStoreReuseNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-store-reuse", context);
  llvm::CallInst *indirectCall = buildCrossGapBranchGuardModule(
      context, module, CrossGapReuseKind::Store);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "store-reuse callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "store-reused RCX was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[3].UnitName == "RCX",
               "store-reused RCX did not retain [RDI,RSI,RDX,RCX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after store-reuse guard test");
}

// B2 负例 3b：RCX 被支配 `icmp eq 0` 守卫消费，但还作为另一直接调用实参，
// 存在其他语义复用，不得触发 B2。
bool testIndirectCrossGapBranchGuardWithDirectCallReuseNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-direct-call-reuse", context);
  llvm::CallInst *indirectCall = buildCrossGapBranchGuardModule(
      context, module, CrossGapReuseKind::DirectCall);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "direct-call-reuse callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "direct-call-reused RCX was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[3].UnitName == "RCX",
               "direct-call-reused RCX did not retain [RDI,RSI,RDX,RCX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after direct-call-reuse guard test");
}

// B2 负例 4：RCX 是纯常量 i64 42（跨 RSI/RDX 间隙）也不得触发 B2。
bool testIndirectCrossGapConstantArgumentNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-constant", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX", "RCX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx = createRegisterGlobal(module, "RCX");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_constant_arg_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    (void)entryRsi;
    (void)entryRdx;
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "fn");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    // RCX is a pure constant argument across the untouched RSI/RDX gaps.
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 42), "RCX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "constant-arg callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "pure constant RCX was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[3].UnitName == "RCX",
               "pure constant RCX did not retain [RDI,RSI,RDX,RCX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after constant-arg guard test");
}

// B1 负例：死零 PHI 除边界 call_in/exit 外还被 store 消费，不得触发 B1。
bool testIndirectCrossGapDeadZeroPhiStoreReuseNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-dead-zero-phi-store-reuse", context);
  llvm::CallInst *indirectCall = buildDeadZeroPhiCrossGapModule(
      context, module, /*negativeGuardedArm=*/false, /*storePhi=*/true);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "dead-zero phi store-reuse callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "dead-zero phi with store reuse was wrongly ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "dead-zero phi store reuse did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after dead-zero phi store test");
}

// B2 负例：比较结果 store 逃逸（`zext i1 %cmp to i8` 后 store 到全局），
// 不得触发 B2，RCX 仍保留为实参。
bool testIndirectCrossGapCompareResultStoreEscapeNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-compare-result-store", context);
  llvm::CallInst *indirectCall = buildCrossGapBranchGuardModule(
      context, module, CrossGapReuseKind::CompareStore);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "compare-result store-escape callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "compare-result store-escaped RCX was wrongly "
                 "ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX" &&
                   indirectIt->second[3].UnitName == "RCX",
               "compare-result store escape did not retain "
               "[RDI,RSI,RDX,RCX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after compare-result store test");
}

// B2 负例：`llvm.ctpop.i32` 结果（PF 校验计算）除标志边界外还被 store 到
// 内存，属于其他语义复用，不得触发 B2，RCX 仍保留为实参。
bool testIndirectCrossGapCtpopStoreEscapeNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-ctpop-store", context);
  llvm::CallInst *indirectCall = buildCrossGapBranchGuardModule(
      context, module, CrossGapReuseKind::CtpopStore);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "ctpop-store callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "ctpop-store RCX was wrongly ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX" &&
                   indirectIt->second[3].UnitName == "RCX",
               "ctpop-store did not retain [RDI,RSI,RDX,RCX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after ctpop-store escape test");
}

// B2 负例：加载定义 `defInst` 经 zext 流入另一 GPR 槽 RDX 的 call_in，
// 同槽检查只允许 RDX 自身或 <=8 位标志寄存器，因此必须拒绝 B2。
bool testIndirectCrossGapDefinitionFeedsOtherSlotCallInNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-other-slot-call-in", context);
  llvm::CallInst *indirectCall = buildCrossGapBranchGuardModule(
      context, module, CrossGapReuseKind::OtherSlotCallIn);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  slots.push_back(makeTestEvidenceRegSlot("RCX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "other-slot call_in callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "other-slot call_in RDX was wrongly ConsumedLocal");
    ok &= expect(rcxSlot != nullptr &&
                     rcxSlot->Origin == Origin::LocalDefinition &&
                     !rcxSlot->ConsumedLocal,
                 "other-slot call_in RCX was wrongly ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 4 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX" &&
                   indirectIt->second[3].UnitName == "RCX",
               "other-slot call_in did not retain [RDI,RSI,RDX,RCX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after other-slot call_in test");
}

enum class MultiSegmentGuardKind {
  AllZeroConstants,
  NonZeroSegmentNotConsumed
};

// 多段 overlaps 负例夹具：RDX 被低 32 位/高 32 位两段 call_in 完整覆盖。
// AllZeroConstants 两段都为常量 0；NonZeroSegmentNotConsumed 低段是
// 受支配守卫的 load i32（满足 B2），高段是 `load + 1` 算术值（非 load 源，
// 不满足 B1/B2），整槽必须拒绝 B2。
llvm::CallInst *buildMultiSegmentCrossGapModule(
    llvm::LLVMContext &context, llvm::Module &module,
    MultiSegmentGuardKind kind) {
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_multi_segment_guard_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    (void)entryRsi;
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "fn");
    llvm::Value *flagAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 16), "flag.addr");
    llvm::Value *flag = builder.CreateLoad(
        i32Type, builder.CreateIntToPtr(flagAddr, ptrType), "flag");
    llvm::Value *cmp = builder.CreateICmpEQ(
        flag, llvm::ConstantInt::get(i32Type, 0), "flag.zero");

    llvm::Value *lowValue = llvm::ConstantInt::get(i32Type, 0);
    llvm::Value *highValue = llvm::ConstantInt::get(i32Type, 0);
    if (kind == MultiSegmentGuardKind::NonZeroSegmentNotConsumed) {
      lowValue = flag;
      llvm::Value *otherAddr = builder.CreateAdd(
          entryRdi, llvm::ConstantInt::get(i64Type, 20), "other.addr");
      llvm::Value *other = builder.CreateLoad(
          i32Type, builder.CreateIntToPtr(otherAddr, ptrType), "other");
      highValue = builder.CreateAdd(
          other, llvm::ConstantInt::get(i32Type, 1), "other.plus.one");
    }
    builder.CreateCondBr(cmp, callBlock, skipBlock);

    builder.SetInsertPoint(callBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i32Type, 32, 0, lowValue, "RDX.lo.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i32Type, 32, 32, highValue, "RDX.hi.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();

    builder.SetInsertPoint(skipBlock);
    builder.CreateRetVoid();
  }
  return indirectCall;
}

// 多段 overlaps 负例 1：RDX 两段都是常量 0，没有非零段满足 B1/B2，不得标
// ConsumedLocal，保留 [RDI,RSI,RDX]。
bool testIndirectCrossGapMultiSegmentAllZeroNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-multi-segment-all-zero", context);
  llvm::CallInst *indirectCall = buildMultiSegmentCrossGapModule(
      context, module, MultiSegmentGuardKind::AllZeroConstants);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "multi-segment all-zero callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "multi-segment all-zero RDX was wrongly ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "multi-segment all-zero did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after multi-segment all-zero test");
}

// 多段 overlaps 负例 2：低段受守卫 load 满足 B2，但高段是算术值不满足
// B1/B2，整槽必须拒绝，保留 [RDI,RSI,RDX]。
bool testIndirectCrossGapMultiSegmentOneSegmentFailsNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-multi-segment-one-fails", context);
  llvm::CallInst *indirectCall = buildMultiSegmentCrossGapModule(
      context, module, MultiSegmentGuardKind::NonZeroSegmentNotConsumed);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "multi-segment one-fails callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "multi-segment partial-consume RDX was wrongly "
                 "ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "multi-segment partial-consume did not retain "
               "[RDI,RSI,RDX]");
  return ok &&
         verifyOk(module,
                  "module failed verifier after multi-segment one-fails test");
}

// B1 负例：守卫先 `trunc i64 %v to i8` 再 `icmp eq i8 %lo, 0`，只证明低 8 位
// 为零，不能证明 `%v == 0`。PHI 不得触发 B1，无论 Sound=false/true。
bool testIndirectCrossGapDeadZeroPhiTruncatedGuardNotConsumedLocal() {
  bool ok = true;
  for (bool sound : {false, true}) {
    llvm::LLVMContext context;
    llvm::Module module("local-ssa-dead-zero-phi-trunc-guard", context);
    llvm::CallInst *indirectCall = buildDeadZeroPhiCrossGapModule(
        context, module, /*negativeGuardedArm=*/false, /*storePhi=*/false,
        /*truncateCompare=*/true);

    std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
    slots.push_back(makeTestEvidenceRegSlot("RDI"));
    slots.push_back(makeTestEvidenceRegSlot("RSI"));
    slots.push_back(makeTestEvidenceRegSlot("RDX"));
    notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
    options.EvidenceSlots = &slots;
    options.Sound = sound;
    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    notdec::bin2llvm::AbiFacts abi =
        notdec::bin2llvm::collectAbiFacts(module, units);
    std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
        notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                  abi, options);

    using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
    const auto *evidence =
        findLocalSsaCallsiteEvidence(callsites, indirectCall);
    ok &= expect(evidence != nullptr && evidence->Indirect,
                 "truncated-zero-guard callsite evidence missing");
    if (evidence != nullptr) {
      const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
      ok &= expect(rdxSlot != nullptr &&
                       rdxSlot->Origin == Origin::LocalDefinition &&
                       !rdxSlot->ConsumedLocal,
                   "truncated-zero-guard RDX was wrongly ConsumedLocal");
    }

    std::map<const llvm::CallBase *,
             std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
        indirectInputs;
    notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
    auto indirectIt = indirectInputs.find(indirectCall);
    ok &= expect(indirectIt != indirectInputs.end() &&
                     indirectIt->second.size() == 3 &&
                     indirectIt->second[0].UnitName == "RDI" &&
                     indirectIt->second[1].UnitName == "RSI" &&
                     indirectIt->second[2].UnitName == "RDX",
                 "truncated-zero-guard did not retain [RDI,RSI,RDX]");
    ok &= verifyOk(
        module, "module failed verifier after truncated-zero-guard test");
  }
  return ok;
}

// B2 负例：加载定义 `%flag` 传给 notdec.sysreg.write.i32 /
// notdec.register.userop.foo 等非边界 helper，属于语义逃逸，不得触发 B2。
bool testIndirectCrossGapHelperCallEscapeNotConsumedLocal() {
  bool ok = true;
  for (CrossGapReuseKind reuse :
       {CrossGapReuseKind::SysRegWriteEscape,
        CrossGapReuseKind::RegisterUserOpEscape}) {
    llvm::LLVMContext context;
    llvm::Module module("local-ssa-cross-gap-helper-escape", context);
    llvm::CallInst *indirectCall =
        buildCrossGapBranchGuardModule(context, module, reuse);

    std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
    slots.push_back(makeTestEvidenceRegSlot("RDI"));
    slots.push_back(makeTestEvidenceRegSlot("RSI"));
    slots.push_back(makeTestEvidenceRegSlot("RDX"));
    slots.push_back(makeTestEvidenceRegSlot("RCX"));
    notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
    options.EvidenceSlots = &slots;
    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    notdec::bin2llvm::AbiFacts abi =
        notdec::bin2llvm::collectAbiFacts(module, units);
    std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
        notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                  abi, options);

    using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
    const auto *evidence =
        findLocalSsaCallsiteEvidence(callsites, indirectCall);
    ok &= expect(evidence != nullptr && evidence->Indirect,
                 "helper-escape callsite evidence missing");
    if (evidence != nullptr) {
      const auto *rcxSlot = findLocalSsaSlotEvidence(*evidence, "RCX");
      ok &= expect(rcxSlot != nullptr &&
                       rcxSlot->Origin == Origin::LocalDefinition &&
                       !rcxSlot->ConsumedLocal,
                   "helper-escaped RCX was wrongly ConsumedLocal");
    }

    std::map<const llvm::CallBase *,
             std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
        indirectInputs;
    notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
    auto indirectIt = indirectInputs.find(indirectCall);
    ok &= expect(indirectIt != indirectInputs.end() &&
                     indirectIt->second.size() == 4 &&
                     indirectIt->second[0].UnitName == "RDI" &&
                     indirectIt->second[1].UnitName == "RSI" &&
                     indirectIt->second[2].UnitName == "RDX" &&
                     indirectIt->second[3].UnitName == "RCX",
                 "helper-escape did not retain [RDI,RSI,RDX,RCX]");
    ok &= verifyOk(module,
                   "module failed verifier after helper-escape test");
  }
  return ok;
}

// 正例：Phase 1 完整 runNativeLocalRegisterSSA 链路下，x86 32 位零扩展写
// `partial_write(@RDX, i32 (zext i8 %load), 0)` +
// `partial_write(@RDX, i32 0, 32)` 汇入 64 位 @RDX 单段 call_in；该值只被
// 支配 `icmp eq 6` 分支守卫消费，间接调用跨未触碰 RSI 间隙，必须命中 B2，
// 只推断 [RDI]（RDX 被标 ConsumedLocal，RSI 不架桥）。
bool testIndirectCrossGapInsertBitsZeroExtendGuardConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-cross-gap-insertbits-zeroext-guard", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  (void)rsi;
  auto *targetSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "insertbits_guard_target");
  auto *oldSlot = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "insertbits_guard_old");
  llvm::Function *partialWrite32 =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialWrite(
          module, rdx->getType(), i32Type, 64, 32);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_insertbits_zeroext_guard_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::BasicBlock *skipBlock =
      llvm::BasicBlock::Create(context, "skip", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = loadRegister(builder, rdi, "RDI", "rdi.entry");
    llvm::Value *tagAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 8), "tag.addr");
    llvm::Value *tag = builder.CreateLoad(
        i8Type, builder.CreateIntToPtr(tagAddr, ptrType), "tag");
    llvm::Value *tag32 = builder.CreateZExt(tag, i32Type, "tag.wide");
    // 构造 insertBitsIntoInteger 风格的位拼装树（与 Phase 1 中两段
    // partial_write 汇入 64 位 @RDX 单段 call_in 后等价）：`or` 的旧值保留臂
    // 被外层 `and 0x000000FF` 完全掩杀，唯一存活源是 zext i8 %tag，整体
    // 等价于 32 位零扩展写。
    llvm::Value *old32 =
        builder.CreateLoad(i32Type, oldSlot, "rdx.old32");
    llvm::Value *keptHigh = builder.CreateAnd(
        old32, llvm::ConstantInt::get(i32Type, 0xFFFFFF00), "rdx.kept_high");
    llvm::Value *lowShifted =
        builder.CreateShl(tag32, llvm::ConstantInt::get(i32Type, 0),
                          "rdx.low_shifted");
    llvm::Value *bitAssembly =
        builder.CreateOr(keptHigh, lowShifted, "rdx.bit_assembly");
    llvm::Value *low32 = builder.CreateAnd(
        bitAssembly, llvm::ConstantInt::get(i32Type, 0x000000FF),
        "rdx.low32");
    builder.CreateCall(
        partialWrite32,
        {rdx, low32, llvm::ConstantInt::get(i64Type, 0)});
    builder.CreateCall(
        partialWrite32,
        {rdx, llvm::ConstantInt::get(i32Type, 0),
         llvm::ConstantInt::get(i64Type, 32)});
    llvm::Value *eq6 = builder.CreateICmpEQ(
        tag, llvm::ConstantInt::get(i8Type, 6), "tag.eq6");
    builder.CreateCondBr(eq6, callBlock, skipBlock);

    builder.SetInsertPoint(callBlock);
    llvm::Value *fn =
        builder.CreateLoad(ptrType, targetSlot, "target.fn");
    indirectCall = builder.CreateCall(voidType, fn);
    builder.CreateRetVoid();

    builder.SetInsertPoint(skipBlock);
    builder.CreateRetVoid();
  }

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten =
      module.getFunction("local_ssa_insertbits_zeroext_guard_caller");
  bool ok = expect(rewritten != nullptr,
                   "insertbits zero-extension guard function missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::SmallVector<const llvm::CallBase *, 2> indirectCalls;
  bool sawRdxCallIn = false;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (call->getCalledFunction() == nullptr) {
      indirectCalls.push_back(call);
    }
    std::optional<notdec::bin2llvm::NativeRegisterBoundaryInfo> info =
        notdec::bin2llvm::parseNativeRegisterBoundary(*call);
    if (info &&
        info->Kind == notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn &&
        info->Global == rdx) {
      sawRdxCallIn = true;
    }
  }
  ok &= expect(indirectCalls.size() == 1,
               "insertbits guard caller did not keep one indirect call");
  if (!indirectCalls.empty()) {
    const std::string text = v7IndirectInputsText(indirectCalls.front());
    ok &= expect(v7InputsTextHasUnit(text, "RDI"),
                 "insertbits guard indirect_inputs missing RDI");
    ok &= expect(!v7InputsTextHasUnit(text, "RSI") &&
                     !v7InputsTextHasUnit(text, "RDX"),
                 "insertbits guard did not hit B2 (RSI/RDX retained)");
  }
  ok &= expect(!sawRdxCallIn,
               "insertbits guard left RDX call_in candidate after B2");
  ok &= expect(indirectCall != nullptr,
               "insertbits guard indirect call was not created");
  return ok && verifyOk(
                   module,
                   "module failed verifier after insertbits guard test");
}

// 复刻 FUN_5d7030：RDX 槽的 %tag 加载值在调用分支仅作 `icmp eq 6` 守卫；
// 兄弟分支把 `%tag - 15` 写入 @RCX 边界（或 store 复用）。当该复用块与
// 调用块 CFG 完全不相交（reuseAfterCall=false）时必须跳过它并命中 B2；
// 当复用块在调用之后可达（reuseAfterCall=true）时必须拒绝 B2。
llvm::CallInst *buildDisjointSiblingReuseTagGuardModule(
    llvm::LLVMContext &context, llvm::Module &module, bool reuseAfterCall) {
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDI", "RSI", "RDX"});
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *rcx =
      createRegisterGlobal(module, "RCX", i32Type, 0, 4);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "local_ssa_disjoint_sibling_reuse_caller", module);
  llvm::BasicBlock *entryBlock =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::BasicBlock *siblingBlock =
      llvm::BasicBlock::Create(context, "sibling", caller);
  llvm::BasicBlock *reuseBlock =
      llvm::BasicBlock::Create(context, "reuse", caller);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(entryBlock);
    llvm::Value *entryRdi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdi,
        i64Type, 64, 0, nullptr, "RDI.entry");
    llvm::Value *entryRsi = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rsi,
        i64Type, 64, 0, nullptr, "RSI.entry");
    llvm::Value *entryRdx = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    (void)entryRsi;
    (void)entryRdx;
    llvm::Value *fn = builder.CreateLoad(
        i64Type, builder.CreateIntToPtr(entryRdi, ptrType), "fn");
    llvm::Value *tagAddr = builder.CreateAdd(
        entryRdi, llvm::ConstantInt::get(i64Type, 24), "tag.addr");
    llvm::Value *tag = builder.CreateLoad(
        i8Type, builder.CreateIntToPtr(tagAddr, ptrType), "tag");
    llvm::Value *wideTag = builder.CreateZExt(tag, i64Type, "tag.wide");
    llvm::Value *eq6 = builder.CreateICmpEQ(
        wideTag, llvm::ConstantInt::get(i64Type, 6), "tag.eq6");
    builder.CreateCondBr(eq6, callBlock,
                         reuseAfterCall ? siblingBlock : reuseBlock);

    builder.SetInsertPoint(callBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, entryRdi, "RDI.call_in", 1);
    // RSI has no call_in: untouched entry gap between RDI and RDX.
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdx,
        i64Type, 64, 0, wideTag, "RDX.call_in", 1);
    indirectCall =
        builder.CreateCall(voidType, builder.CreateIntToPtr(fn, ptrType));
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    if (reuseAfterCall) {
      builder.CreateBr(reuseBlock);
    } else {
      builder.CreateRetVoid();
    }

    builder.SetInsertPoint(siblingBlock);
    builder.CreateRetVoid();

    // Shared reuse block: `lea -15(%rdx), %ecx` written into @RCX boundary.
    builder.SetInsertPoint(reuseBlock);
    llvm::Value *sibWide = builder.CreateZExt(tag, i32Type, "reuse.wide");
    llvm::Value *sibAdjusted = builder.CreateAdd(
        sibWide, llvm::ConstantInt::get(i32Type, static_cast<uint32_t>(-15)),
        "reuse.adjusted");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rcx,
        i32Type, 32, 0, sibAdjusted, "RCX.lo.call_in", 1);
    builder.CreateRetVoid();
  }
  return indirectCall;
}

bool testIndirectCrossGapDisjointSiblingReuseConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-disjoint-sibling-reuse", context);
  llvm::CallInst *indirectCall = buildDisjointSiblingReuseTagGuardModule(
      context, module, /*reuseAfterCall=*/false);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "disjoint sibling-reuse callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     rdxSlot->ConsumedLocal,
                 "disjoint sibling-reuse RDX was not marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 1 &&
                   indirectIt->second[0].UnitName == "RDI",
               "disjoint sibling-reuse did not infer only [RDI]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after disjoint sibling-reuse test");
}

bool testIndirectCrossGapReachableSiblingReuseNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-reachable-sibling-reuse", context);
  llvm::CallInst *indirectCall = buildDisjointSiblingReuseTagGuardModule(
      context, module, /*reuseAfterCall=*/true);

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("RDX"));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "reachable sibling-reuse callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdxSlot = findLocalSsaSlotEvidence(*evidence, "RDX");
    ok &= expect(rdxSlot != nullptr &&
                     rdxSlot->Origin == Origin::LocalDefinition &&
                     !rdxSlot->ConsumedLocal,
                 "reachable sibling-reuse RDX was wrongly marked ConsumedLocal");
  }

  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  auto indirectIt = indirectInputs.find(indirectCall);
  ok &= expect(indirectIt != indirectInputs.end() &&
                   indirectIt->second.size() == 3 &&
                   indirectIt->second[0].UnitName == "RDI" &&
                   indirectIt->second[1].UnitName == "RSI" &&
                   indirectIt->second[2].UnitName == "RDX",
               "reachable sibling-reuse did not retain [RDI,RSI,RDX]");
  return ok && verifyOk(
                   module,
                   "module failed verifier after reachable sibling-reuse test");
}

uint64_t countRawGlobalLoadStores(const llvm::Module &module,
                                  const llvm::GlobalVariable *global) {
  uint64_t count = 0;
  for (const llvm::Function &function : module) {
    for (const llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getPointerOperand()->stripPointerCasts() == global) {
          ++count;
        }
      } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand()->stripPointerCasts() == global) {
          ++count;
        }
      }
    }
  }
  return count;
}

bool valueDerivedFrom(llvm::Value *root, llvm::Value *target,
                      unsigned budget = 128) {
  llvm::SmallVector<llvm::Value *, 16> worklist{root};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty() && budget-- != 0) {
    llvm::Value *value = worklist.pop_back_val();
    if (value == nullptr || !seen.insert(value).second) {
      continue;
    }
    if (value == target) {
      return true;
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

llvm::Value *stripBitCastChain(llvm::Value *value) {
  while (auto *cast = llvm::dyn_cast_or_null<llvm::BitCastInst>(value)) {
    value = cast->getOperand(0);
  }
  return value;
}

bool testLocalVectorRegisterLoadStoreCanonicalization() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-access", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *v4i16Type = llvm::FixedVectorType::get(i16Type, 4);
  auto *v2i32Type = llvm::FixedVectorType::get(i32Type, 2);
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *sinkA = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_sink_a");
  auto *sinkB = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_sink_b");
  auto *sinkC = new llvm::GlobalVariable(
      module, i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_sink_c");

  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {v4i16Type, i64Type}, false);
  llvm::Function *user = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "vector_register_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *v4 = user->getArg(0);
  llvm::Value *wide = user->getArg(1);

  // store <4 x i16> -> load <2 x i32>, no !notdec.register.access metadata.
  builder.CreateStore(v4, mm2);
  llvm::Value *vecLoad =
      builder.CreateLoad(v2i32Type, mm2, "mm2.vec.load");
  builder.CreateStore(vecLoad, sinkA);

  // Mixed store i64 -> load <2 x i32>.
  builder.CreateStore(wide, mm2);
  llvm::Value *mixedLoad =
      builder.CreateLoad(v2i32Type, mm2, "mm2.mixed.load");
  builder.CreateStore(mixedLoad, sinkB);

  // store <4 x i16> -> notdec.partial_read.i64.i8.
  builder.CreateStore(v4, mm2);
  llvm::Function *partialRead =
      notdec::bin2llvm::getOrInsertNativeRegisterPartialRead(
          module, mm2->getType(), i8Type, 64, 8);
  llvm::Value *partial = builder.CreateCall(
      partialRead, {mm2, llvm::ConstantInt::get(i64Type, 8)},
      "mm2.partial");
  builder.CreateStore(partial, sinkC);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten = module.getFunction("vector_register_user");
  bool ok = expect(rewritten != nullptr,
                   "vector register user function missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::GlobalVariable *remaining = module.getGlobalVariable("MM2");
  uint64_t rawAccesses =
      remaining == nullptr ? 0 : countRawGlobalLoadStores(module, remaining);
  ok &= expect(rawAccesses == 0,
               "vector register canonicalization left raw MM2 loads/stores");
  bool residualPartial = false;
  for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->getCalledFunction() != nullptr &&
        call->getCalledFunction()->getName().starts_with(
            "notdec.partial_read.i64.i8")) {
      residualPartial = true;
    }
  }
  ok &= expect(!residualPartial,
               "vector register partial_read was not folded into SSA");
  llvm::Value *argV4 = rewritten->getArg(0);
  llvm::Value *argWide = rewritten->getArg(1);
  llvm::StoreInst *sinkAStore = findStoreToGlobal(*rewritten, sinkA);
  llvm::StoreInst *sinkBStore = findStoreToGlobal(*rewritten, sinkB);
  llvm::StoreInst *sinkCStore = findStoreToGlobal(*rewritten, sinkC);
  ok &= expect(sinkAStore != nullptr, "vector register sink A store missing");
  ok &= expect(sinkBStore != nullptr, "vector register sink B store missing");
  ok &= expect(sinkCStore != nullptr, "vector register sink C store missing");
  if (sinkAStore != nullptr) {
    llvm::Value *value = sinkAStore->getValueOperand();
    ok &= expect(valueDerivedFrom(value, argV4),
                 "vector register sink A value does not flow from the "
                 "<4 x i16> store");
    ok &= expect(!valueDerivedFrom(value, argWide),
                 "vector register sink A value unexpectedly flows from the "
                 "i64 store");
  }
  if (sinkBStore != nullptr) {
    llvm::Value *value = sinkBStore->getValueOperand();
    ok &= expect(valueDerivedFrom(value, argWide),
                 "vector register sink B value does not flow from the i64 "
                 "store");
    ok &= expect(!valueDerivedFrom(value, argV4),
                 "vector register sink B value unexpectedly flows from the "
                 "<4 x i16> store");
  }
  if (sinkCStore != nullptr) {
    llvm::Value *value = sinkCStore->getValueOperand();
    ok &= expect(value->getType() == i8Type,
                 "vector register sink C value lost i8 type");
    ok &= expect(valueDerivedFrom(value, argV4),
                 "vector register partial read does not flow from the "
                 "<4 x i16> store");
    ok &= expect(!valueDerivedFrom(value, argWide),
                 "vector register partial read unexpectedly flows from the "
                 "i64 store");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after vector register access test");
}

bool testLocalVectorRegisterCrossBlockPhi() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-phi", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i16Type = llvm::Type::getInt16Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *v4i16Type = llvm::FixedVectorType::get(i16Type, 4);
  auto *v2i32Type = llvm::FixedVectorType::get(i32Type, 2);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *sink = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_phi_sink");

  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(context), {v4i16Type, i64Type}, false);
  llvm::Function *user = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "vector_register_phi_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", user);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", user);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", user);
  llvm::Value *v4 = user->getArg(0);
  llvm::Value *wide = user->getArg(1);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *conditionValue =
      loadRegister(builder, rdi, "RDI", "phi.cond");
  llvm::Value *condition = builder.CreateICmpNE(
      conditionValue, llvm::ConstantInt::get(i64Type, 0));
  builder.CreateCondBr(condition, left, right);

  builder.SetInsertPoint(left);
  builder.CreateStore(v4, mm2);
  builder.CreateBr(merge);

  builder.SetInsertPoint(right);
  builder.CreateStore(wide, mm2);
  builder.CreateBr(merge);

  builder.SetInsertPoint(merge);
  llvm::Value *loaded =
      builder.CreateLoad(v2i32Type, mm2, "mm2.phi.load");
  builder.CreateStore(loaded, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::NativeLocalRegisterSSAOptions options;
  options.RunStandardSimplification = false;
  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module, options);

  llvm::Function *rewritten = module.getFunction("vector_register_phi_user");
  bool ok = expect(rewritten != nullptr,
                   "vector register phi user function missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::GlobalVariable *remaining = module.getGlobalVariable("MM2");
  uint64_t rawAccesses =
      remaining == nullptr ? 0 : countRawGlobalLoadStores(module, remaining);
  ok &= expect(rawAccesses == 0,
               "cross-block vector register phi left raw MM2 loads/stores");
  llvm::StoreInst *sinkStore = findStoreToGlobal(*rewritten, sink);
  ok &= expect(sinkStore != nullptr,
               "cross-block vector register sink store missing");
  if (sinkStore != nullptr) {
    llvm::Value *sinkValue = sinkStore->getValueOperand();
    ok &= expect(sinkValue->getType() == v2i32Type,
                 "cross-block vector register sink value lost <2 x i32> type");
    auto *phi =
        llvm::dyn_cast_or_null<llvm::PHINode>(stripBitCastChain(sinkValue));
    ok &= expect(phi != nullptr && phi->getType() == i64Type,
                 "cross-block vector register sink value is not a bitcast of "
                 "an i64 PHI");
    if (phi != nullptr) {
      ok &= expect(phi->getParent() == merge,
                   "cross-block vector register i64 PHI not in merge block");
      if (phi->getParent() == merge) {
        llvm::Value *leftIncoming = phi->getIncomingValueForBlock(left);
        llvm::Value *rightIncoming = phi->getIncomingValueForBlock(right);
        llvm::Value *argV4 = rewritten->getArg(0);
        llvm::Value *argWide = rewritten->getArg(1);
        ok &= expect(leftIncoming != nullptr &&
                         valueDerivedFrom(leftIncoming, argV4) &&
                         !valueDerivedFrom(leftIncoming, argWide),
                     "left PHI incoming does not flow from the <4 x i16> "
                     "store");
        ok &= expect(rightIncoming != nullptr &&
                         valueDerivedFrom(rightIncoming, argWide) &&
                         !valueDerivedFrom(rightIncoming, argV4),
                     "right PHI incoming does not flow from the i64 store");
      }
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after vector register phi test");
}

bool testLocalVectorRegisterCanonicalizationNegativeCases() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-negative", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i1Type = llvm::Type::getInt1Ty(context);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *v4i1Type = llvm::FixedVectorType::get(i1Type, 4);
  auto *v2i32Type = llvm::FixedVectorType::get(i32Type, 2);
  auto *v2ptrType = llvm::FixedVectorType::get(ptrType, 2);
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *sinkI1 = new llvm::GlobalVariable(
      module, v4i1Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_negative_i1_sink");
  auto *sinkPtr = new llvm::GlobalVariable(
      module, v2ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_negative_ptr_sink");
  auto *sinkI32 = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_negative_i32_sink");

  llvm::Function *user = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "vector_register_negative_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  llvm::LoadInst *i1Load =
      builder.CreateLoad(v4i1Type, mm2, "mm2.i1.load");
  builder.CreateStore(i1Load, sinkI1);
  llvm::LoadInst *ptrLoad =
      builder.CreateLoad(v2ptrType, mm2, "mm2.ptr.load");
  builder.CreateStore(ptrLoad, sinkPtr);
  llvm::Value *offsetGep = builder.CreateGEP(
      i8Type, mm2, {builder.getInt64(4)}, "mm2.offset.gep");
  llvm::LoadInst *gepLoad =
      builder.CreateLoad(v2i32Type, offsetGep, "mm2.gep.load");
  builder.CreateStore(gepLoad, sinkI32);
  llvm::LoadInst *volatileLoad =
      builder.CreateLoad(v2i32Type, mm2, "mm2.volatile.load");
  volatileLoad->setVolatile(true);
  builder.CreateStore(volatileLoad, sinkI32);
  llvm::StoreInst *volatileStore = builder.CreateStore(
      llvm::Constant::getNullValue(v2i32Type), mm2);
  volatileStore->setVolatile(true);
  llvm::LoadInst *atomicLoad =
      builder.CreateLoad(v2i32Type, mm2, "mm2.atomic.load");
  atomicLoad->setAtomic(llvm::AtomicOrdering::SequentiallyConsistent);
  builder.CreateStore(atomicLoad, sinkI32);
  llvm::StoreInst *atomicStore = builder.CreateStore(
      llvm::Constant::getNullValue(v2i32Type), mm2);
  atomicStore->setAtomic(llvm::AtomicOrdering::SequentiallyConsistent);
  builder.CreateRetVoid();

  auto countLoads = [&]() {
    uint64_t count = 0;
    for (const llvm::Instruction &inst : llvm::instructions(*user)) {
      if (llvm::isa<llvm::LoadInst>(&inst)) {
        ++count;
      }
    }
    return count;
  };
  auto countStores = [&]() {
    uint64_t count = 0;
    for (const llvm::Instruction &inst : llvm::instructions(*user)) {
      if (llvm::isa<llvm::StoreInst>(&inst)) {
        ++count;
      }
    }
    return count;
  };
  uint64_t loadsBefore = countLoads();
  uint64_t storesBefore = countStores();

  bool ok = verifyOk(module, "negative vector register input failed verifier");
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t rewritten =
      notdec::bin2llvm::canonicalizeVectorRegisterAccesses(module, units);
  ok &= expect(rewritten == 0,
               "negative vector register accesses were unexpectedly rewritten");
  ok &= verifyOk(module,
                 "module failed verifier after negative vector register "
                 "canonicalization");

  uint64_t directMm2Loads = 0;
  uint64_t directMm2Stores = 0;
  uint64_t canonicalizedAccesses = 0;
  uint64_t i1Loads = 0;
  uint64_t ptrLoads = 0;
  uint64_t gepLoads = 0;
  uint64_t volatileLoads = 0;
  uint64_t volatileStores = 0;
  uint64_t atomicLoads = 0;
  uint64_t atomicStores = 0;
  for (const llvm::Instruction &inst : llvm::instructions(*user)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    const llvm::Value *pointer =
        load != nullptr ? load->getPointerOperand()
                        : (store != nullptr ? store->getPointerOperand()
                                            : nullptr);
    if (pointer == nullptr) {
      continue;
    }
    if (load != nullptr && load->getType() == i64Type) {
      ++canonicalizedAccesses;
    }
    if (store != nullptr &&
        store->getValueOperand()->getType() == i64Type) {
      ++canonicalizedAccesses;
    }
    if (pointer->stripPointerCasts() == mm2) {
      if (load != nullptr) {
        ++directMm2Loads;
        if (load->getType() == v4i1Type && !load->isVolatile() &&
            !load->isAtomic()) {
          ++i1Loads;
        }
        if (load->getType() == v2ptrType && !load->isVolatile() &&
            !load->isAtomic()) {
          ++ptrLoads;
        }
        if (load->getType() == v2i32Type) {
          if (load->isVolatile()) {
            ++volatileLoads;
          }
          if (load->isAtomic()) {
            ++atomicLoads;
          }
        }
      } else if (store != nullptr) {
        ++directMm2Stores;
        if (store->getValueOperand()->getType() == v2i32Type) {
          if (store->isVolatile()) {
            ++volatileStores;
          }
          if (store->isAtomic()) {
            ++atomicStores;
          }
        }
      }
    }
    if (load != nullptr && pointer == offsetGep) {
      if (load->getType() == v2i32Type && !load->isVolatile() &&
          !load->isAtomic()) {
        ++gepLoads;
      }
    }
  }
  ok &= expect(countLoads() == loadsBefore,
               "negative vector register canonicalization changed load count");
  ok &= expect(countStores() == storesBefore,
               "negative vector register canonicalization changed store "
               "count");
  ok &= expect(directMm2Loads == 4,
               "negative direct MM2 load count changed");
  ok &= expect(directMm2Stores == 2,
               "negative direct MM2 store count changed");
  ok &= expect(canonicalizedAccesses == 0,
               "negative vector register accesses produced canonicalized "
               "integer accesses");
  ok &= expect(i1Loads == 1, "<4 x i1> vector load was canonicalized");
  ok &= expect(ptrLoads == 1, "<2 x ptr> vector load was canonicalized");
  ok &= expect(gepLoads == 1,
               "non-zero-offset GEP vector load was canonicalized");
  ok &= expect(volatileLoads == 1, "volatile vector load was canonicalized");
  ok &= expect(volatileStores == 1,
               "volatile vector store was canonicalized");
  ok &= expect(atomicLoads == 1, "atomic vector load was canonicalized");
  ok &= expect(atomicStores == 1, "atomic vector store was canonicalized");
  return ok;
}

bool testLocalVectorRegisterAdditionalPositiveTypes() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-positive-types", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i8Type = llvm::Type::getInt8Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *v8i8Type = llvm::FixedVectorType::get(i8Type, 8);
  auto *v2f32Type = llvm::FixedVectorType::get(floatType, 2);
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *sinkI8 = new llvm::GlobalVariable(
      module, v8i8Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_i8_sink");
  auto *sinkFloat = new llvm::GlobalVariable(
      module, v2f32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_float_sink");

  auto *functionType =
      llvm::FunctionType::get(voidType, {v8i8Type, v2f32Type}, false);
  llvm::Function *user = llvm::Function::Create(
      functionType, llvm::GlobalValue::InternalLinkage,
      "vector_register_positive_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *bytes = user->getArg(0);
  llvm::Value *floats = user->getArg(1);

  builder.CreateStore(bytes, mm2);
  llvm::Value *loadedBytes =
      builder.CreateLoad(v8i8Type, mm2, "mm2.i8.load");
  builder.CreateStore(loadedBytes, sinkI8);

  builder.CreateStore(floats, mm2);
  llvm::Value *loadedFloats =
      builder.CreateLoad(v2f32Type, mm2, "mm2.float.load");
  builder.CreateStore(loadedFloats, sinkFloat);
  builder.CreateRetVoid();

  (void)notdec::bin2llvm::runNativeLocalRegisterSSA(module);

  llvm::Function *rewritten =
      module.getFunction("vector_register_positive_user");
  bool ok = expect(rewritten != nullptr,
                   "vector register positive type user function missing");
  if (rewritten == nullptr) {
    return false;
  }
  llvm::GlobalVariable *remaining = module.getGlobalVariable("MM2");
  uint64_t rawAccesses =
      remaining == nullptr ? 0 : countRawGlobalLoadStores(module, remaining);
  ok &= expect(rawAccesses == 0,
               "positive vector register types left raw MM2 loads/stores");
  llvm::Value *argBytes = rewritten->getArg(0);
  llvm::Value *argFloats = rewritten->getArg(1);
  llvm::StoreInst *i8Store = findStoreToGlobal(*rewritten, sinkI8);
  llvm::StoreInst *floatStore = findStoreToGlobal(*rewritten, sinkFloat);
  ok &= expect(i8Store != nullptr, "<8 x i8> sink store missing");
  ok &= expect(floatStore != nullptr, "<2 x float> sink store missing");
  if (i8Store != nullptr) {
    llvm::Value *value = i8Store->getValueOperand();
    ok &= expect(value->getType() == v8i8Type,
                 "<8 x i8> sink value lost its vector type");
    ok &= expect(valueDerivedFrom(value, argBytes) &&
                     !valueDerivedFrom(value, argFloats),
                 "<8 x i8> sink value does not flow from the <8 x i8> store");
  }
  if (floatStore != nullptr) {
    llvm::Value *value = floatStore->getValueOperand();
    ok &= expect(value->getType() == v2f32Type,
                 "<2 x float> sink value lost its vector type");
    ok &= expect(valueDerivedFrom(value, argFloats) &&
                     !valueDerivedFrom(value, argBytes),
                 "<2 x float> sink value does not flow from the <2 x float> "
                 "store");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after positive vector register "
                   "type test");
}

bool testLocalVectorRegisterMetadataSafety() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-metadata", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *floatType = llvm::Type::getFloatTy(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *v2i32Type = llvm::FixedVectorType::get(i32Type, 2);
  auto *v2f32Type = llvm::FixedVectorType::get(floatType, 2);
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *rangeSink = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_metadata_range_sink");
  auto *fpmathSink = new llvm::GlobalVariable(
      module, v2f32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_metadata_fpmath_sink");

  llvm::Function *rangeUser = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "vector_metadata_range_user", module);
  llvm::BasicBlock *rangeEntry =
      llvm::BasicBlock::Create(context, "entry", rangeUser);
  llvm::IRBuilder<> rangeBuilder(rangeEntry);
  llvm::LoadInst *rangeLoad =
      rangeBuilder.CreateLoad(v2i32Type, mm2, "mm2.range.load");
  llvm::Metadata *rangeFields[] = {
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(i32Type, 0)),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(i32Type, 100)),
  };
  rangeLoad->setMetadata(llvm::LLVMContext::MD_range,
                         llvm::MDNode::get(context, rangeFields));
  llvm::MDNode *rangeAccess = registerAccessMetadata(context, "MM2", 8);
  rangeLoad->setMetadata("notdec.register.access", rangeAccess);
  rangeBuilder.CreateStore(rangeLoad, rangeSink);
  rangeBuilder.CreateRetVoid();

  llvm::Function *fpmathUser = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "vector_metadata_fpmath_user", module);
  llvm::BasicBlock *fpmathEntry =
      llvm::BasicBlock::Create(context, "entry", fpmathUser);
  llvm::IRBuilder<> fpmathBuilder(fpmathEntry);
  llvm::LoadInst *fpmathLoad =
      fpmathBuilder.CreateLoad(v2f32Type, mm2, "mm2.fpmath.load");
  llvm::Metadata *fpmathFields[] = {llvm::ConstantAsMetadata::get(
      llvm::ConstantFP::get(floatType, 4.0))};
  fpmathLoad->setMetadata(llvm::LLVMContext::MD_fpmath,
                          llvm::MDNode::get(context, fpmathFields));
  llvm::MDNode *fpmathAccess = registerAccessMetadata(context, "MM2", 8);
  fpmathLoad->setMetadata("notdec.register.access", fpmathAccess);
  fpmathBuilder.CreateStore(fpmathLoad, fpmathSink);
  fpmathBuilder.CreateRetVoid();

  bool ok = verifyOk(module, "vector metadata input module failed verifier");
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t rewritten =
      notdec::bin2llvm::canonicalizeVectorRegisterAccesses(module, units);
  ok &= expect(rewritten == 2,
               "vector metadata canonicalization did not rewrite both loads");
  ok &= verifyOk(
      module,
      "module failed verifier after vector metadata canonicalization");

  uint64_t rawVectorLoads = 0;
  uint64_t canonicalizedLoads = 0;
  bool sawRangeAccess = false;
  bool sawFpmathAccess = false;
  bool unsafeRangeMetadata = false;
  bool unsafeFpmathMetadata = false;
  for (llvm::Function &function : module) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load->getPointerOperand() != mm2) {
        continue;
      }
      if (llvm::isa<llvm::FixedVectorType>(load->getType())) {
        ++rawVectorLoads;
        continue;
      }
      if (load->getType() == i64Type) {
        ++canonicalizedLoads;
        if (load->getMetadata(llvm::LLVMContext::MD_range) != nullptr) {
          unsafeRangeMetadata = true;
        }
        if (load->getMetadata(llvm::LLVMContext::MD_fpmath) != nullptr) {
          unsafeFpmathMetadata = true;
        }
        if (load->getMetadata("notdec.register.access") == rangeAccess) {
          sawRangeAccess = true;
        }
        if (load->getMetadata("notdec.register.access") == fpmathAccess) {
          sawFpmathAccess = true;
        }
      }
    }
  }
  ok &= expect(rawVectorLoads == 0,
               "vector metadata canonicalization left raw vector loads");
  ok &= expect(canonicalizedLoads == 2,
               "vector metadata canonicalization did not produce i64 loads");
  ok &= expect(!unsafeRangeMetadata,
               "!range metadata leaked onto canonicalized integer load");
  ok &= expect(!unsafeFpmathMetadata,
               "!fpmath metadata leaked onto canonicalized integer load");
  ok &= expect(sawRangeAccess,
               "!notdec.register.access metadata lost on !range vector load");
  ok &= expect(sawFpmathAccess,
               "!notdec.register.access metadata lost on !fpmath vector load");
  return ok;
}

bool testLocalVectorRegisterPointerPhiAndSelectLoads() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-pointer", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *v2i32Type = llvm::FixedVectorType::get(i32Type, 2);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  llvm::GlobalVariable *mm3 = createRegisterGlobal(module, "MM3");
  auto *phiSink = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_pointer_phi_sink");
  auto *selectSink = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_pointer_select_sink");

  {
    llvm::Function *user = llvm::Function::Create(
        llvm::FunctionType::get(voidType, {}, false),
        llvm::GlobalValue::InternalLinkage,
        "vector_register_pointer_phi_user", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", user);
    llvm::BasicBlock *left =
        llvm::BasicBlock::Create(context, "left", user);
    llvm::BasicBlock *right =
        llvm::BasicBlock::Create(context, "right", user);
    llvm::BasicBlock *merge =
        llvm::BasicBlock::Create(context, "merge", user);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *condValue =
        loadRegister(builder, rdi, "RDI", "ptr.phi.cond");
    llvm::Value *cond = builder.CreateICmpNE(
        condValue, llvm::ConstantInt::get(i64Type, 0));
    builder.CreateCondBr(cond, left, right);
    builder.SetInsertPoint(left);
    builder.CreateBr(merge);
    builder.SetInsertPoint(right);
    builder.CreateBr(merge);
    builder.SetInsertPoint(merge);
    llvm::PHINode *pointerPhi =
        builder.CreatePHI(ptrType, 2, "vector.pointer.phi");
    pointerPhi->addIncoming(mm2, left);
    pointerPhi->addIncoming(mm3, right);
    llvm::LoadInst *load = builder.CreateAlignedLoad(
        v2i32Type, pointerPhi, llvm::Align(4), "mm2.vector.phi.load");
    builder.CreateStore(load, phiSink);
    builder.CreateRetVoid();
  }

  {
    llvm::Function *user = llvm::Function::Create(
        llvm::FunctionType::get(voidType, {}, false),
        llvm::GlobalValue::InternalLinkage,
        "vector_register_pointer_select_user", module);
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", user);
    llvm::IRBuilder<> builder(entry);
    llvm::Value *condValue =
        loadRegister(builder, rdi, "RDI", "ptr.select.cond");
    llvm::Value *cond = builder.CreateICmpNE(
        condValue, llvm::ConstantInt::get(i64Type, 0));
    llvm::Value *pointerSelect =
        builder.CreateSelect(cond, mm2, mm3, "vector.pointer.select");
    llvm::LoadInst *load = builder.CreateAlignedLoad(
        v2i32Type, pointerSelect, llvm::Align(4),
        "mm2.vector.select.load");
    builder.CreateStore(load, selectSink);
    builder.CreateRetVoid();
  }

  bool ok = verifyOk(module, "pointer vector register input failed verifier");
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t rewritten =
      notdec::bin2llvm::canonicalizeVectorRegisterAccesses(module, units);
  ok &= expect(rewritten == 2,
               "pointer PHI/select vector register loads were not rewritten");
  ok &= verifyOk(
      module,
      "module failed verifier after pointer PHI/select vector register "
      "canonicalization");

  llvm::Function *phiUser =
      module.getFunction("vector_register_pointer_phi_user");
  llvm::Function *selectUser =
      module.getFunction("vector_register_pointer_select_user");
  ok &= expect(phiUser != nullptr && selectUser != nullptr,
               "pointer vector register user functions missing");
  if (phiUser != nullptr) {
    ok &= expect(!hasLoadFromPhiPointer(*phiUser),
                 "vector pointer PHI load was not split into direct register "
                 "loads");
  }
  if (selectUser != nullptr) {
    bool hasLoadFromSelectPointer = false;
    for (const llvm::Instruction &inst : llvm::instructions(*selectUser)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load != nullptr &&
          llvm::isa<llvm::SelectInst>(load->getPointerOperand())) {
        hasLoadFromSelectPointer = true;
      }
    }
    ok &= expect(!hasLoadFromSelectPointer,
                 "vector pointer select load was not split into direct "
                 "register loads");
  }
  uint64_t rawVectorLoads = 0;
  uint64_t mm2I64Loads = 0;
  uint64_t mm3I64Loads = 0;
  for (llvm::Function *function : {phiUser, selectUser}) {
    if (function == nullptr) {
      continue;
    }
    for (const llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr) {
        continue;
      }
      if (llvm::isa<llvm::FixedVectorType>(load->getType())) {
        ++rawVectorLoads;
      }
      if (load->getType() == i64Type) {
        if (load->getPointerOperand()->stripPointerCasts() == mm2) {
          ++mm2I64Loads;
        }
        if (load->getPointerOperand()->stripPointerCasts() == mm3) {
          ++mm3I64Loads;
        }
      }
    }
  }
  ok &= expect(rawVectorLoads == 0,
               "pointer PHI/select vector register canonicalization left raw "
               "vector loads");
  ok &= expect(mm2I64Loads >= 1 && mm3I64Loads >= 1,
               "pointer PHI/select vector loads did not split into "
               "per-register i64 loads");
  return ok;
}

// 负例：混合寄存器全局与 RAM 指针的 select 上的向量 load 必须保持原样，
// 否则会把 RAM 分支误当成寄存器全局访问。
bool testLocalVectorRegisterMixedPointerSelectRejected() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-mixed-select", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *v2i32Type = llvm::FixedVectorType::get(i32Type, 2);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *sink = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_mixed_select_sink");

  llvm::Function *user = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage,
      "vector_register_mixed_select_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *condValue =
      loadRegister(builder, rdi, "RDI", "mixed.select.cond");
  llvm::Value *cond = builder.CreateICmpNE(
      condValue, llvm::ConstantInt::get(i64Type, 0));
  llvm::AllocaInst *ramPtr =
      builder.CreateAlloca(i64Type, nullptr, "ramPtr");
  llvm::Value *pointerSelect =
      builder.CreateSelect(cond, mm2, ramPtr, "vector.mixed.select");
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      v2i32Type, pointerSelect, llvm::Align(4),
      "mm2.mixed.select.vector.load");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  bool ok =
      verifyOk(module, "mixed register/RAM select input failed verifier");
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t rewritten =
      notdec::bin2llvm::canonicalizeVectorRegisterAccesses(module, units);
  ok &= expect(rewritten == 0,
               "mixed register/RAM pointer select vector load was "
               "unexpectedly rewritten");
  ok &= verifyOk(module,
                 "module failed verifier after mixed register/RAM pointer "
                 "select negative test");

  llvm::Function *rewrittenUser =
      module.getFunction("vector_register_mixed_select_user");
  ok &= expect(rewrittenUser != nullptr,
               "mixed register/RAM select user function missing");
  if (rewrittenUser != nullptr) {
    uint64_t vectorLoads = 0;
    uint64_t unexpectedI64Loads = 0;
    for (const llvm::Instruction &inst : llvm::instructions(*rewrittenUser)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr) {
        continue;
      }
      if (load->getType() == v2i32Type) {
        ++vectorLoads;
      } else if (load->getType() == i64Type &&
                 load->getPointerOperand()->stripPointerCasts() != rdi) {
        ++unexpectedI64Loads;
      }
    }
    ok &= expect(vectorLoads == 1,
                 "mixed register/RAM pointer select <2 x i32> load was "
                 "removed");
    ok &= expect(unexpectedI64Loads == 0,
                 "mixed register/RAM pointer select produced an i64 load");
    llvm::StoreInst *sinkStore =
        findStoreToGlobal(*rewrittenUser, sink);
    ok &= expect(sinkStore != nullptr,
                 "mixed register/RAM select sink store missing");
    if (sinkStore != nullptr) {
      auto *storedLoad =
          llvm::dyn_cast<llvm::LoadInst>(sinkStore->getValueOperand());
      ok &= expect(
          storedLoad != nullptr && storedLoad->getType() == v2i32Type &&
              llvm::isa<llvm::SelectInst>(storedLoad->getPointerOperand()),
          "mixed register/RAM pointer select load was not left untouched");
    }
  }
  return ok;
}

// 负例：混合寄存器全局与 RAM 指针的 phi 上的向量 load 必须保持原样。
bool testLocalVectorRegisterMixedPointerPhiRejected() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-vector-register-mixed-phi", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbi(module);
  auto *i32Type = llvm::Type::getInt32Ty(context);
  auto *i64Type = llvm::Type::getInt64Ty(context);
  auto *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType = llvm::Type::getVoidTy(context);
  auto *v2i32Type = llvm::FixedVectorType::get(i32Type, 2);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *mm2 = createRegisterGlobal(module, "MM2");
  auto *sink = new llvm::GlobalVariable(
      module, v2i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "vector_register_mixed_phi_sink");

  llvm::Function *user = llvm::Function::Create(
      llvm::FunctionType::get(voidType, {}, false),
      llvm::GlobalValue::InternalLinkage,
      "vector_register_mixed_phi_user", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", user);
  llvm::BasicBlock *left =
      llvm::BasicBlock::Create(context, "left", user);
  llvm::BasicBlock *right =
      llvm::BasicBlock::Create(context, "right", user);
  llvm::BasicBlock *merge =
      llvm::BasicBlock::Create(context, "merge", user);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *condValue =
      loadRegister(builder, rdi, "RDI", "mixed.phi.cond");
  llvm::Value *cond = builder.CreateICmpNE(
      condValue, llvm::ConstantInt::get(i64Type, 0));
  llvm::AllocaInst *ramPtr =
      builder.CreateAlloca(i64Type, nullptr, "ramPtr");
  builder.CreateCondBr(cond, left, right);
  builder.SetInsertPoint(left);
  builder.CreateBr(merge);
  builder.SetInsertPoint(right);
  builder.CreateBr(merge);
  builder.SetInsertPoint(merge);
  llvm::PHINode *pointerPhi =
      builder.CreatePHI(ptrType, 2, "vector.mixed.phi");
  pointerPhi->addIncoming(mm2, left);
  pointerPhi->addIncoming(ramPtr, right);
  llvm::LoadInst *load = builder.CreateAlignedLoad(
      v2i32Type, pointerPhi, llvm::Align(4),
      "mm2.mixed.phi.vector.load");
  builder.CreateStore(load, sink);
  builder.CreateRetVoid();

  bool ok = verifyOk(module, "mixed register/RAM phi input failed verifier");
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  uint64_t rewritten =
      notdec::bin2llvm::canonicalizeVectorRegisterAccesses(module, units);
  ok &= expect(rewritten == 0,
               "mixed register/RAM pointer phi vector load was unexpectedly "
               "rewritten");
  ok &= verifyOk(module,
                 "module failed verifier after mixed register/RAM pointer "
                 "phi negative test");

  llvm::Function *rewrittenUser =
      module.getFunction("vector_register_mixed_phi_user");
  ok &= expect(rewrittenUser != nullptr,
               "mixed register/RAM phi user function missing");
  if (rewrittenUser != nullptr) {
    uint64_t vectorLoads = 0;
    uint64_t unexpectedI64Loads = 0;
    for (const llvm::Instruction &inst : llvm::instructions(*rewrittenUser)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr) {
        continue;
      }
      if (load->getType() == v2i32Type) {
        ++vectorLoads;
      } else if (load->getType() == i64Type &&
                 load->getPointerOperand()->stripPointerCasts() != rdi) {
        ++unexpectedI64Loads;
      }
    }
    ok &= expect(vectorLoads == 1,
                 "mixed register/RAM pointer phi <2 x i32> load was removed");
    ok &= expect(unexpectedI64Loads == 0,
                 "mixed register/RAM pointer phi produced an i64 load");
    llvm::StoreInst *sinkStore = findStoreToGlobal(*rewrittenUser, sink);
    ok &= expect(sinkStore != nullptr,
                 "mixed register/RAM phi sink store missing");
    if (sinkStore != nullptr) {
      auto *storedLoad =
          llvm::dyn_cast<llvm::LoadInst>(sinkStore->getValueOperand());
      ok &= expect(
          storedLoad != nullptr && storedLoad->getType() == v2i32Type &&
              llvm::isa<llvm::PHINode>(storedLoad->getPointerOperand()),
          "mixed register/RAM pointer phi load was not left untouched");
    }
  }
  return ok;
}

void attachFloatSpillTestAbi(llvm::Module &module, unsigned floatInputs) {
  notdec::bin2llvm::NativeAbiSpec abi;
  abi.PrototypeName = "__float_spill_cross_gap_test";
  abi.StackPointerRegister = "RSP";
  abi.StackPointerSpace = "register";
  for (llvm::StringRef name : {"RDI", "RSI"}) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 1;
    input.MaxSize = 8;
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = name.str();
    abi.Inputs.push_back(input);
  }
  for (unsigned index = 0; index < floatInputs; ++index) {
    notdec::bin2llvm::NativeAbiParamEntry input;
    input.MinSize = 4;
    input.MaxSize = 8;
    input.MetaType = "float";
    input.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    input.Storage.Name = ("XMM" + std::to_string(index) + "_Qa");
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
  for (unsigned index = 0; index < floatInputs; ++index) {
    notdec::bin2llvm::NativeAbiEffect killedFloat;
    killedFloat.Kind = notdec::bin2llvm::NativeAbiEffectKind::KilledByCall;
    killedFloat.Storage.Kind =
        notdec::bin2llvm::NativeAbiStorageKind::Register;
    killedFloat.Storage.Name = "XMM" + std::to_string(index);
    abi.Effects.push_back(killedFloat);
  }
  for (llvm::StringRef name : {"RBX", "RBP"}) {
    notdec::bin2llvm::NativeAbiEffect unaffected;
    unaffected.Kind = notdec::bin2llvm::NativeAbiEffectKind::Unaffected;
    unaffected.Storage.Kind = notdec::bin2llvm::NativeAbiStorageKind::Register;
    unaffected.Storage.Name = name.str();
    abi.Effects.push_back(unaffected);
  }
  notdec::bin2llvm::attachNativeAbiMetadata(module, abi);
}

llvm::GlobalVariable *createTestZmmRegister(llvm::Module &module,
                                            const std::string &name) {
  return createRegisterGlobal(
      module, name, llvm::IntegerType::get(module.getContext(), 512), 0, 64);
}

llvm::CallInst *
createTestFloatCallIn(llvm::IRBuilder<> &builder, llvm::GlobalVariable *reg,
                      llvm::Type *valueType, uint32_t bitWidth,
                      uint64_t bitOffset, llvm::Value *value,
                      const std::string &name, uint64_t callsiteId) {
  llvm::CallInst *node = notdec::bin2llvm::createNativeRegisterBoundary(
      builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, reg,
      valueType, bitWidth, bitOffset, value, name, callsiteId);
  node->setMetadata("notdec.register.float_write",
                    llvm::MDNode::get(builder.getContext(), {}));
  return node;
}

bool testFloatCrossGapSpilledBitcastConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-bitcast", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 3);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *rsi = createRegisterGlobal(module, "RSI");
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  llvm::GlobalVariable *zmm2 = createTestZmmRegister(module, "ZMM2");
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_bitcast_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_bitcast_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_bitcast_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    builder.CreateStore(d, frameSlot);
    llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 7), "RDI.call_in", 1);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rsi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 9), "RSI.call_in", 1);
    createTestFloatCallIn(builder, zmm2, i64Type, 64, 0, bits,
                          "ZMM2.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("RSI"));
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM2", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr && !evidence->Indirect,
               "float-spill bitcast callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *rsiSlot = findLocalSsaSlotEvidence(*evidence, "RSI");
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    const auto *zmm2Slot = findLocalSsaSlotEvidence(*evidence, "ZMM2");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::LocalDefinition &&
                     !rdiSlot->ConsumedLocal,
                 "float-spill bitcast RDI slot misclassified");
    ok &= expect(rsiSlot != nullptr &&
                     rsiSlot->Origin == Origin::LocalDefinition &&
                     !rsiSlot->ConsumedLocal,
                 "float-spill bitcast RSI slot misclassified");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill bitcast untouched ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::ForwardedEntry &&
                     !zmm1Slot->CallerInput && !zmm1Slot->ConsumedLocal,
                 "float-spill bitcast untouched ZMM1 gap misclassified");
    ok &= expect(zmm2Slot != nullptr &&
                     zmm2Slot->Origin == Origin::LocalDefinition &&
                     zmm2Slot->ConsumedLocal,
                 "float-spill bitcast ZMM2 was not marked ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_bitcast_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   !prototypeIt->second.VarArg &&
                   prototypeIt->second.FixedArgs == 2,
               "float-spill bitcast did not infer two integer args");
  if (prototypeIt != prototypes.end()) {
    for (notdec::bin2llvm::NativeExternalPrototype::ValueType type :
         prototypeIt->second.TypedParams) {
      ok &= expect(
          type != notdec::bin2llvm::NativeExternalPrototype::ValueType::Double,
          "float-spill bitcast inferred a fake double argument");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after float-spill bitcast test");
}

bool testFloatCrossGapSpilledIndirectFloat32ConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-indirect-f32", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 4);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *ptrType = llvm::PointerType::get(context, 0);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  llvm::GlobalVariable *zmm2 = createTestZmmRegister(module, "ZMM2");
  llvm::GlobalVariable *zmm3 = createTestZmmRegister(module, "ZMM3");
  (void)zmm0;
  (void)zmm1;
  (void)zmm2;
  auto *targetSlot = new llvm::GlobalVariable(
      module, ptrType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_indirect_target");
  auto *intSource = new llvm::GlobalVariable(
      module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_indirect_source");
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_indirect_caller", module);
  llvm::CallInst *indirectCall = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *target =
        builder.CreateLoad(ptrType, targetSlot, "indirect.target");
    llvm::Value *v = builder.CreateLoad(i32Type, intSource, "spilled.f32");
    builder.CreateStore(v, frameSlot);
    createTestFloatCallIn(builder, zmm3, i32Type, 32, 0, v, "ZMM3.lo.call_in",
                          1);
    createTestFloatCallIn(builder, zmm3, i32Type, 32, 32,
                          llvm::ConstantInt::get(i32Type, 0),
                          "ZMM3.hi.call_in", 1);
    indirectCall = builder.CreateCall(voidType, target);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*indirectCall, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM2", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM3", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, indirectCall);
  ok &= expect(evidence != nullptr && evidence->Indirect,
               "float-spill indirect callsite evidence missing");
  if (evidence != nullptr) {
    for (const char *gapName : {"ZMM0", "ZMM1", "ZMM2"}) {
      const auto *gapSlot = findLocalSsaSlotEvidence(*evidence, gapName);
      ok &= expect(gapSlot != nullptr &&
                       gapSlot->Origin == Origin::ForwardedEntry &&
                       !gapSlot->CallerInput && !gapSlot->ConsumedLocal,
                   "float-spill indirect untouched gap misclassified");
    }
    const auto *zmm3Slot = findLocalSsaSlotEvidence(*evidence, "ZMM3");
    ok &= expect(zmm3Slot != nullptr &&
                     zmm3Slot->Origin == Origin::LocalDefinition &&
                     zmm3Slot->ConsumedLocal,
                 "float-spill indirect ZMM3 was not marked ConsumedLocal");
  }
  std::map<const llvm::CallBase *,
           std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot>>
      indirectInputs;
  notdec::bin2llvm::inferIndirectCallInputs(callsites, indirectInputs);
  ok &= expect(indirectInputs.find(indirectCall) == indirectInputs.end(),
               "float-spill indirect call did not infer zero float args");
  return ok &&
         verifyOk(module,
                  "module failed verifier after float-spill indirect test");
}

bool testFloatCrossGapSpilledCrossBlockDominatedStoreConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-cross-block", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  (void)zmm0;
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_cross_block_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_cross_block_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_cross_block_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    llvm::Value *wide = builder.CreateBitCast(d, i64Type, "spilled.bits");
    builder.CreateStore(wide, frameSlot);
    builder.CreateBr(callBlock);

    builder.SetInsertPoint(callBlock);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 5), "RDI.call_in", 1);
    llvm::Value *lo = builder.CreateTrunc(wide, i32Type, "spilled.lo");
    llvm::Value *hiShift =
        builder.CreateLShr(wide, llvm::ConstantInt::get(i64Type, 32),
                           "spilled.hi.shift");
    llvm::Value *hi = builder.CreateTrunc(hiShift, i32Type, "spilled.hi");
    createTestFloatCallIn(builder, zmm1, i32Type, 32, 0, lo,
                          "ZMM1.lo.call_in", 1);
    createTestFloatCallIn(builder, zmm1, i32Type, 32, 32, hi,
                          "ZMM1.hi.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill cross-block callsite evidence missing");
  if (evidence != nullptr) {
    const auto *rdiSlot = findLocalSsaSlotEvidence(*evidence, "RDI");
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(rdiSlot != nullptr &&
                     rdiSlot->Origin == Origin::LocalDefinition &&
                     !rdiSlot->ConsumedLocal,
                 "float-spill cross-block RDI slot misclassified");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill cross-block ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     zmm1Slot->ConsumedLocal,
                 "float-spill cross-block ZMM1 was not marked ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_cross_block_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   !prototypeIt->second.VarArg &&
                   prototypeIt->second.FixedArgs == 1,
               "float-spill cross-block did not infer one integer arg");
  if (prototypeIt != prototypes.end()) {
    for (notdec::bin2llvm::NativeExternalPrototype::ValueType type :
         prototypeIt->second.TypedParams) {
      ok &= expect(
          type != notdec::bin2llvm::NativeExternalPrototype::ValueType::Double,
          "float-spill cross-block inferred a fake double argument");
    }
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after float-spill cross-block test");
}

bool testFloatCrossGapSpilledDownwardFreezeBitcastConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-downward-cast", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *rdi = createRegisterGlobal(module, "RDI");
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  (void)zmm0;
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_downward_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_downward_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_downward_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
    llvm::Value *storedBits =
        builder.CreateBitCast(d, i64Type, "spilled.store.bits");
    llvm::Value *frozen =
        builder.CreateFreeze(storedBits, "spilled.store.frozen");
    builder.CreateStore(frozen, frameSlot);
    notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::CallIn, rdi,
        i64Type, 64, 0, llvm::ConstantInt::get(i64Type, 5), "RDI.call_in", 1);
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("RDI"));
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill downward cast callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill downward cast ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     zmm1Slot->ConsumedLocal,
                 "float-spill downward cast ZMM1 was not ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_downward_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   !prototypeIt->second.VarArg &&
                   prototypeIt->second.FixedArgs == 1,
               "float-spill downward cast did not infer one integer arg");
  if (prototypeIt != prototypes.end()) {
    for (notdec::bin2llvm::NativeExternalPrototype::ValueType type :
         prototypeIt->second.TypedParams) {
      ok &= expect(
          type != notdec::bin2llvm::NativeExternalPrototype::ValueType::Double,
          "float-spill downward cast inferred a fake double argument");
    }
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after float-spill downward cast test");
}

bool testFloatCrossGapNoGapSpilledArgumentNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-no-gap", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 1);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_nogap_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_nogap_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_nogap_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    builder.CreateStore(d, frameSlot);
    llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
    createTestFloatCallIn(builder, zmm0, i64Type, 64, 0, bits,
                          "ZMM0.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill no-gap callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::LocalDefinition &&
                     !zmm0Slot->ConsumedLocal,
                 "float-spill no-gap ZMM0 was wrongly marked ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_nogap_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 1 &&
                   prototypeIt->second.TypedParams.size() == 1 &&
                   prototypeIt->second.TypedParams[0] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double,
               "float-spill no-gap ZMM0 was not preserved as float arg");
  return ok && verifyOk(module,
                        "module failed verifier after float-spill no-gap test");
}

bool testFloatCrossGapContinuousLocalPrefixSpillNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-local-prefix", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_local_prefix_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_local_prefix_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_local_prefix_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "local.prefix.f32");
    llvm::Value *d0 =
        builder.CreateFPExt(loadedFloat, doubleType, "local.prefix.f64");
    llvm::Value *bits0 =
        builder.CreateBitCast(d0, i64Type, "local.prefix.bits");
    createTestFloatCallIn(builder, zmm0, i64Type, 64, 0, bits0,
                          "ZMM0.call_in", 1);
    llvm::Value *d1 = builder.CreateFAdd(
        d0, llvm::ConstantFP::get(doubleType, 1.0), "local.prefix.next");
    builder.CreateStore(d1, frameSlot);
    llvm::Value *bits1 =
        builder.CreateBitCast(d1, i64Type, "local.prefix.spill.bits");
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits1,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill local-prefix callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::LocalDefinition &&
                     !zmm0Slot->ConsumedLocal,
                 "float-spill local-prefix ZMM0 misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     !zmm1Slot->ConsumedLocal,
                 "float-spill local-prefix ZMM1 was wrongly ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_local_prefix_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 2 &&
                   prototypeIt->second.TypedParams.size() == 2 &&
                   prototypeIt->second.TypedParams[0] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double &&
                   prototypeIt->second.TypedParams[1] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double,
               "float-spill local-prefix did not retain both float args");
  return ok && verifyOk(
                   module,
                   "module failed verifier after float-spill local-prefix test");
}

bool testFloatCrossGapCallerInputGapSpillNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-caller-input-gap", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  llvm::Type *zmmType = llvm::IntegerType::get(context, 512);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  auto *zmmSink = new llvm::GlobalVariable(
      module, zmmType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_caller_input_sink");
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_caller_input_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_caller_input_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_caller_input_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *entryZmm0 = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, zmm0,
        zmmType, 512, 0, nullptr, "ZMM0.entry");
    llvm::Value *realUse = builder.CreateAdd(
        entryZmm0, llvm::ConstantInt::get(zmmType, 1), "zmm0.entry.use");
    builder.CreateStore(realUse, zmmSink);
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "caller.input.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "caller.input.f64");
    builder.CreateStore(d, frameSlot);
    llvm::Value *bits = builder.CreateBitCast(d, i64Type, "caller.input.bits");
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill caller-input callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill caller-input ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     !zmm1Slot->ConsumedLocal,
                 "float-spill caller-input ZMM1 was wrongly ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_caller_input_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 2 &&
                   prototypeIt->second.TypedParams.size() == 2 &&
                   prototypeIt->second.TypedParams[0] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double &&
                   prototypeIt->second.TypedParams[1] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double,
               "float-spill caller-input did not retain both float args");
  return ok && verifyOk(
                   module,
                   "module failed verifier after float-spill caller-input test");
}

bool testFloatCrossGapOrdinaryRamOrNonDominatingStoreNotConsumedLocal() {
  bool ok = true;
  for (bool nonDominating : {false, true}) {
    llvm::LLVMContext context;
    llvm::Module module(nonDominating
                            ? "local-ssa-float-spill-non-dominating"
                            : "local-ssa-float-spill-ordinary-ram",
                        context);
    module.setDataLayout("e-p:64:64");
    attachFloatSpillTestAbi(module, 2);
    llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    llvm::Type *floatType = llvm::Type::getFloatTy(context);
    llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    auto *frameType = llvm::ArrayType::get(i8Type, 64);
    llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
    llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
    (void)zmm0;
    auto *floatSource = new llvm::GlobalVariable(
        module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "float_spill_store_target_source");
    llvm::Function *unknownExt = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage,
        "float_spill_store_target_ext", module);
    llvm::Function *caller = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        "float_spill_store_target_caller", module);
    llvm::CallInst *call = nullptr;
    if (!nonDominating) {
      llvm::IRBuilder<> builder(
          llvm::BasicBlock::Create(context, "entry", caller));
      llvm::AllocaInst *ram =
          builder.CreateAlloca(frameType, nullptr, "ordinary_ram");
      llvm::Value *ramSlot = builder.CreateInBoundsGEP(
          frameType, ram, {builder.getInt64(0), builder.getInt64(8)},
          "ordinary.ram.slot");
      llvm::Value *loadedFloat =
          builder.CreateLoad(floatType, floatSource, "spilled.f32");
      llvm::Value *d =
          builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
      builder.CreateStore(d, ramSlot);
      llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
      createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                            "ZMM1.call_in", 1);
      call = builder.CreateCall(voidType, unknownExt);
      notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
      builder.CreateRetVoid();
    } else {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", caller);
      llvm::BasicBlock *storeBlock =
          llvm::BasicBlock::Create(context, "store", caller);
      llvm::BasicBlock *callBlock =
          llvm::BasicBlock::Create(context, "call", caller);
      llvm::IRBuilder<> builder(entry);
      llvm::AllocaInst *frame =
          builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
      llvm::Value *loadedFloat =
          builder.CreateLoad(floatType, floatSource, "spilled.f32");
      llvm::Value *d =
          builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
      llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
      builder.CreateCondBr(llvm::ConstantInt::getTrue(context), storeBlock,
                           callBlock);

      builder.SetInsertPoint(storeBlock);
      llvm::Value *frameSlot = builder.CreateInBoundsGEP(
          frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
          "spill.slot");
      builder.CreateStore(d, frameSlot);
      builder.CreateRetVoid();

      builder.SetInsertPoint(callBlock);
      createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                            "ZMM1.call_in", 1);
      call = builder.CreateCall(voidType, unknownExt);
      notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
      builder.CreateRetVoid();
    }

    std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
    slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
    slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
    notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
    options.EvidenceSlots = &slots;
    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    notdec::bin2llvm::AbiFacts abi =
        notdec::bin2llvm::collectAbiFacts(module, units);
    std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
        notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(
            module, units, abi, options);

    using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
    const auto *evidence =
        findLocalSsaCallsiteEvidence(callsites, call);
    ok &= expect(evidence != nullptr,
                 "float-spill store-target callsite evidence missing");
    if (evidence != nullptr) {
      const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
      const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
      ok &= expect(zmm0Slot != nullptr &&
                       zmm0Slot->Origin == Origin::ForwardedEntry &&
                       !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                   "float-spill store-target ZMM0 gap misclassified");
      ok &= expect(zmm1Slot != nullptr &&
                       zmm1Slot->Origin == Origin::LocalDefinition &&
                       !zmm1Slot->ConsumedLocal,
                   "float-spill store-target ZMM1 was wrongly ConsumedLocal");
    }
    notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
    (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites,
                                                    units, false);
    auto prototypeIt = prototypes.find("float_spill_store_target_ext");
    ok &= expect(prototypeIt != prototypes.end() &&
                     prototypeIt->second.FixedArgs == 2 &&
                     prototypeIt->second.TypedParams.size() == 2 &&
                     prototypeIt->second.TypedParams[0] ==
                         notdec::bin2llvm::NativeExternalPrototype::ValueType::
                             Double &&
                     prototypeIt->second.TypedParams[1] ==
                         notdec::bin2llvm::NativeExternalPrototype::ValueType::
                             Double,
                 "float-spill store-target did not retain both float args");
    ok &= verifyOk(module,
                   "module failed verifier after float-spill store-target test");
  }
  return ok;
}

bool testFloatCrossGapSpillDisabledInSoundMode() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-sound-mode", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  (void)zmm0;
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_sound_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_sound_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_sound_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    builder.CreateStore(d, frameSlot);
    llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  options.Sound = true;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence =
      findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill sound-mode callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill sound-mode ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     !zmm1Slot->ConsumedLocal,
                 "float-spill sound-mode ZMM1 was wrongly ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_sound_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 2 &&
                   prototypeIt->second.TypedParams.size() == 2 &&
                   prototypeIt->second.TypedParams[0] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double &&
                   prototypeIt->second.TypedParams[1] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double,
               "float-spill sound-mode did not retain both float args");
  return ok &&
         verifyOk(module,
                  "module failed verifier after float-spill sound-mode test");
}

bool testFloatCrossGapUnreachableCallBlockStoreNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-unreachable-call", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  (void)zmm0;
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_unreachable_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_unreachable_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_unreachable_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::BasicBlock *callBlock =
      llvm::BasicBlock::Create(context, "call", caller);
  llvm::CallInst *call = nullptr;
  llvm::Value *storedDouble = nullptr;
  {
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    storedDouble =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    builder.CreateStore(storedDouble, frameSlot);
    builder.CreateRetVoid();

    builder.SetInsertPoint(callBlock);
    llvm::Value *bits =
        builder.CreateBitCast(storedDouble, i64Type, "spilled.bits");
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill unreachable-call callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill unreachable-call ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     !zmm1Slot->ConsumedLocal,
                 "float-spill unreachable-call ZMM1 was wrongly ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_unreachable_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 2 &&
                   prototypeIt->second.TypedParams.size() == 2 &&
                   prototypeIt->second.TypedParams[0] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double &&
                   prototypeIt->second.TypedParams[1] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double,
               "float-spill unreachable-call did not retain both float args");
  return ok &&
         verifyOk(module,
                  "module failed verifier after float-spill unreachable test");
}

bool testFloatCrossGapConstantDerivedValueNotConsumedLocal() {
  bool ok = true;
  for (int variant = 0; variant < 2; ++variant) {
    const bool useBitcast = variant == 1;
    llvm::LLVMContext context;
    llvm::Module module(useBitcast ? "local-ssa-float-spill-bitcast-const"
                                   : "local-ssa-float-spill-freeze-const",
                        context);
    module.setDataLayout("e-p:64:64");
    attachFloatSpillTestAbi(module, 2);
    llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
    llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    auto *frameType = llvm::ArrayType::get(i8Type, 64);
    llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
    llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
    (void)zmm0;
    const std::string extName =
        useBitcast ? "float_spill_bitcast_const_ext"
                   : "float_spill_freeze_const_ext";
    llvm::Function *unknownExt = llvm::Function::Create(
        voidType, llvm::GlobalValue::ExternalLinkage, extName, module);
    llvm::Function *caller = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        useBitcast ? "float_spill_bitcast_const_caller"
                   : "float_spill_freeze_const_caller",
        module);
    llvm::CallInst *call = nullptr;
    {
      llvm::IRBuilder<> builder(
          llvm::BasicBlock::Create(context, "entry", caller));
      llvm::AllocaInst *frame =
          builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
      llvm::Value *frameSlot = builder.CreateInBoundsGEP(
          frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
          "spill.slot");
      llvm::Value *rawValue = nullptr;
      if (useBitcast) {
        auto *global = new llvm::GlobalVariable(
            module, i32Type, false, llvm::GlobalValue::ExternalLinkage,
            nullptr, "float_spill_bitcast_const_global");
        llvm::Constant *constant = llvm::ConstantVector::get(
            {llvm::ConstantExpr::getPtrToInt(global, i32Type),
             llvm::ConstantInt::get(i32Type, 2)});
        builder.CreateStore(constant, frameSlot);
        rawValue = builder.Insert(new llvm::BitCastInst(
            constant, i64Type, "const.spill.bits"));
      } else {
        auto *global = new llvm::GlobalVariable(
            module, i64Type, false, llvm::GlobalValue::ExternalLinkage,
            nullptr, "float_spill_freeze_const_global");
        llvm::Constant *constant =
            llvm::ConstantExpr::getPtrToInt(global, i64Type);
        builder.CreateStore(constant, frameSlot);
        rawValue = builder.Insert(
            new llvm::FreezeInst(constant, "const.spill.frozen"));
      }
      createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, rawValue,
                            "ZMM1.call_in", 1);
      call = builder.CreateCall(voidType, unknownExt);
      notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
      builder.CreateRetVoid();
    }

    std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
    slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
    slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
    notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
    options.EvidenceSlots = &slots;
    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    notdec::bin2llvm::AbiFacts abi =
        notdec::bin2llvm::collectAbiFacts(module, units);
    std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
        notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(
            module, units, abi, options);

    using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
    const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
    ok &= expect(evidence != nullptr,
                 "float-spill constant-derived callsite evidence missing");
    if (evidence != nullptr) {
      const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
      const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
      ok &= expect(zmm0Slot != nullptr &&
                       zmm0Slot->Origin == Origin::ForwardedEntry &&
                       !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                   "float-spill constant-derived ZMM0 gap misclassified");
      ok &= expect(zmm1Slot != nullptr &&
                       zmm1Slot->Origin == Origin::LocalDefinition &&
                       !zmm1Slot->ConsumedLocal,
                   "float-spill constant-derived ZMM1 was wrongly "
                   "ConsumedLocal");
    }
    notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
    (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites,
                                                    units, false);
    auto prototypeIt = prototypes.find(extName);
    ok &= expect(prototypeIt != prototypes.end() &&
                     prototypeIt->second.FixedArgs == 2 &&
                     prototypeIt->second.TypedParams.size() == 2 &&
                     prototypeIt->second.TypedParams[0] ==
                         notdec::bin2llvm::NativeExternalPrototype::ValueType::
                             Double &&
                     prototypeIt->second.TypedParams[1] ==
                         notdec::bin2llvm::NativeExternalPrototype::ValueType::
                             Double,
                 "float-spill constant-derived did not retain both float "
                 "args");
    ok &= verifyOk(
        module,
        "module failed verifier after float-spill constant-derived test");
  }
  return ok;
}

bool testFloatCrossGapNonByteAlignedLShrNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-lshr-unaligned", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  (void)zmm0;
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_lshr_unaligned_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_lshr_unaligned_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *entryZmm =
        notdec::bin2llvm::createNativeRegisterBoundary(
            builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
            zmm1, i64Type, 64, 0, nullptr, "ZMM1.entry");
    builder.CreateStore(entryZmm, frameSlot);
    llvm::Value *shifted = builder.CreateLShr(
        entryZmm, llvm::ConstantInt::get(i64Type, 3), "entry.lshr3");
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, shifted,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill lshr-unaligned callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill lshr-unaligned ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     !zmm1Slot->ConsumedLocal,
                 "float-spill lshr-unaligned ZMM1 was wrongly ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_lshr_unaligned_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 2 &&
                   prototypeIt->second.TypedParams.size() == 2 &&
                   prototypeIt->second.TypedParams[0] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double &&
                   prototypeIt->second.TypedParams[1] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double,
               "float-spill lshr-unaligned did not retain both float args");
  return ok && verifyOk(
                   module,
                   "module failed verifier after float-spill lshr test");
}

bool testFloatCrossGapConsumedPreviousEntryNotUntouchedGap() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-consumed-gap", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_consumed_gap_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_consumed_gap_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_consumed_gap_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *entryZmm0 =
        notdec::bin2llvm::createNativeRegisterBoundary(
            builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
            zmm0, i64Type, 64, 0, nullptr, "ZMM0.entry");
    llvm::CallInst *zmm0Node = createTestFloatCallIn(
        builder, zmm0, i64Type, 64, 0, entryZmm0, "ZMM0.call_in", 1);
    zmm0Node->setMetadata("notdec.register.consumed_local",
                          llvm::MDNode::get(context, {}));
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    builder.CreateStore(d, frameSlot);
    llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill consumed-gap callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ExplicitCopy &&
                     zmm0Slot->ConsumedLocal,
                 "float-spill consumed-gap ZMM0 misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     !zmm1Slot->ConsumedLocal,
                 "float-spill consumed-gap ZMM1 was wrongly ConsumedLocal");
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after float-spill consumed-gap test");
}

bool testFloatCrossGapByteAlignedLShrEntryBoundaryNotConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-lshr-entry-boundary", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  llvm::GlobalVariable *rbx = createRegisterGlobal(module, "RBX");
  (void)zmm0;
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_lshr_entry_boundary_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_lshr_entry_boundary_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *entryRbx =
        notdec::bin2llvm::createNativeRegisterBoundary(
            builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry,
            rbx, i64Type, 64, 0, nullptr, "RBX.entry");
    builder.CreateStore(entryRbx, frameSlot);
    llvm::Value *shifted = builder.CreateLShr(
        entryRbx, llvm::ConstantInt::get(i64Type, 32), "entry.lshr32");
    llvm::Value *shiftedHigh =
        builder.CreateTrunc(shifted, i32Type, "entry.lshr32.lo");
    createTestFloatCallIn(builder, zmm1, i32Type, 32, 0,
                          llvm::ConstantInt::get(i32Type, 0), "ZMM1.lo.call_in",
                          1);
    createTestFloatCallIn(builder, zmm1, i32Type, 32, 32, shiftedHigh,
                          "ZMM1.hi.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill lshr-entry-boundary callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill lshr-entry-boundary ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     !zmm1Slot->ConsumedLocal,
                 "float-spill lshr-entry-boundary ZMM1 was wrongly "
                 "ConsumedLocal");
  }
  notdec::bin2llvm::NativeExternalPrototypeMap prototypes;
  (void)notdec::bin2llvm::inferExternalCallShapes(prototypes, callsites, units,
                                                  false);
  auto prototypeIt = prototypes.find("float_spill_lshr_entry_boundary_ext");
  ok &= expect(prototypeIt != prototypes.end() &&
                   prototypeIt->second.FixedArgs == 2 &&
                   prototypeIt->second.TypedParams.size() == 2 &&
                   prototypeIt->second.TypedParams[0] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double &&
                   prototypeIt->second.TypedParams[1] ==
                       notdec::bin2llvm::NativeExternalPrototype::ValueType::
                           Double,
               "float-spill lshr-entry-boundary did not retain both float "
               "args");
  return ok && verifyOk(
                   module,
                   "module failed verifier after float-spill lshr-entry-"
                   "boundary test");
}

bool testFloatCrossGapRenamedNativeFrameSpillConsumedLocal() {
  llvm::LLVMContext context;
  llvm::Module module("local-ssa-float-spill-renamed-frame", context);
  module.setDataLayout("e-p:64:64");
  attachFloatSpillTestAbi(module, 2);
  llvm::Type *i8Type = llvm::Type::getInt8Ty(context);
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  llvm::Type *floatType = llvm::Type::getFloatTy(context);
  llvm::Type *doubleType = llvm::Type::getDoubleTy(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  auto *frameType = llvm::ArrayType::get(i8Type, 64);
  llvm::GlobalVariable *zmm0 = createTestZmmRegister(module, "ZMM0");
  llvm::GlobalVariable *zmm1 = createTestZmmRegister(module, "ZMM1");
  (void)zmm0;
  auto *floatSource = new llvm::GlobalVariable(
      module, floatType, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "float_spill_renamed_frame_source");
  llvm::Function *unknownExt = llvm::Function::Create(
      voidType, llvm::GlobalValue::ExternalLinkage,
      "float_spill_renamed_frame_ext", module);
  llvm::Function *caller = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "float_spill_renamed_frame_caller", module);
  llvm::CallInst *call = nullptr;
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", caller));
    llvm::AllocaInst *frame =
        builder.CreateAlloca(frameType, nullptr, "notdec_stack.native.1");
    llvm::Value *frameSlot = builder.CreateInBoundsGEP(
        frameType, frame, {builder.getInt64(0), builder.getInt64(8)},
        "spill.slot");
    llvm::Value *loadedFloat =
        builder.CreateLoad(floatType, floatSource, "spilled.f32");
    llvm::Value *d =
        builder.CreateFPExt(loadedFloat, doubleType, "spilled.f64");
    builder.CreateStore(d, frameSlot);
    llvm::Value *bits = builder.CreateBitCast(d, i64Type, "spilled.bits");
    createTestFloatCallIn(builder, zmm1, i64Type, 64, 0, bits,
                          "ZMM1.call_in", 1);
    call = builder.CreateCall(voidType, unknownExt);
    notdec::bin2llvm::setNativeRegisterCallsiteId(*call, 1);
    builder.CreateRetVoid();
  }

  std::vector<notdec::bin2llvm::NativeRegisterCallInputSlot> slots;
  slots.push_back(makeTestEvidenceRegSlot("ZMM0", 0, 64, true));
  slots.push_back(makeTestEvidenceRegSlot("ZMM1", 0, 64, true));
  notdec::bin2llvm::LocalSsaCallsiteEvidenceOptions options;
  options.EvidenceSlots = &slots;
  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  std::vector<notdec::bin2llvm::NativeRegisterExternalCallsite> callsites =
      notdec::bin2llvm::collectLocalSsaExternalCallsiteEvidence(module, units,
                                                                abi, options);

  bool ok = true;
  using Origin = notdec::bin2llvm::NativeRegisterCallsiteValueOrigin;
  const auto *evidence = findLocalSsaCallsiteEvidence(callsites, call);
  ok &= expect(evidence != nullptr,
               "float-spill renamed-frame callsite evidence missing");
  if (evidence != nullptr) {
    const auto *zmm0Slot = findLocalSsaSlotEvidence(*evidence, "ZMM0");
    const auto *zmm1Slot = findLocalSsaSlotEvidence(*evidence, "ZMM1");
    ok &= expect(zmm0Slot != nullptr &&
                     zmm0Slot->Origin == Origin::ForwardedEntry &&
                     !zmm0Slot->CallerInput && !zmm0Slot->ConsumedLocal,
                 "float-spill renamed-frame ZMM0 gap misclassified");
    ok &= expect(zmm1Slot != nullptr &&
                     zmm1Slot->Origin == Origin::LocalDefinition &&
                     zmm1Slot->ConsumedLocal,
                 "float-spill renamed-frame ZMM1 was not ConsumedLocal");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after float-spill renamed-frame test");
}

// 正例：常量 Or 与常量 And 对称保留向上暴露使用掩码的 bit 0。
// `or i64 %RDX.entry, 0x2400000000000001` 存入内存后，Phase 1 的
// MayUseEntryMask 不能截成 0xDBFFFFFFFFFFFFFE；Phase 2 与
// buildDemandSignatureShapes 必须建出 i64 RDX 形参槽，且 Phase 3 不产生
// entry.gap_read / partial_read(@RDX)。
bool testLocalSsaEffectSummaryOrConstantKeepsEntryBitZero() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-or-const-bit0", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "or_const_rdx_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "or_const_entry_rdx",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    llvm::Value *merged = builder.CreateOr(
        entry, llvm::ConstantInt::get(i64Type, 0x2400000000000001ULL),
        "rdx.or.const");
    builder.CreateStore(merged, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, "or_const_entry_rdx");
  ok &= expect(functionFacts != nullptr, "or const bit0 facts missing");
  if (functionFacts != nullptr) {
    auto regIt = functionFacts->Registers.find("RDX");
    ok &= expect(regIt != functionFacts->Registers.end(),
                 "or const bit0 RDX facts missing");
    if (regIt != functionFacts->Registers.end()) {
      ok &= expect(regIt->second.MayUseEntryMask.getBitWidth() == 64 &&
                       regIt->second.MayUseEntryMask[0] &&
                       localSsaMaskEquals(regIt->second.MayUseEntryMask, ~0ULL),
                   "or const bit0 stripped the RDX entry mask bit0");
      ok &= expect(regIt->second.RawMayUseEntryMask.getBitWidth() == 64 &&
                       regIt->second.RawMayUseEntryMask[0],
                   "or const bit0 RawMayUseEntryMask lost bit0");
    }
  }
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOptions);
  std::map<llvm::Function *, notdec::bin2llvm::SignatureShape> shapes =
      notdec::bin2llvm::buildDemandSignatureShapes(module, demand, units, abi);
  llvm::Function *shaped = module.getFunction("or_const_entry_rdx");
  ok &= expect(shaped != nullptr,
               "or const bit0 function missing after demand analysis");
  auto shapeIt = shaped == nullptr ? shapes.end() : shapes.find(shaped);
  ok &= expect(shapeIt != shapes.end(), "or const bit0 demand shape missing");
  if (shapeIt != shapes.end()) {
    const notdec::bin2llvm::SignatureShape &shape = shapeIt->second;
    ok &= expect(shape.Params.size() == 1,
                 "or const bit0 did not build exactly one RDX parameter slot");
    if (shape.Params.size() == 1) {
      const notdec::bin2llvm::NativeSignatureSlot &slot = shape.Params.front();
      ok &= expect(slot.Unit != nullptr && slot.Unit->Name == "RDX",
                   "or const bit0 parameter slot is not RDX");
      ok &= expect(slot.OffsetBits == 0 && slot.SizeBits == 64 &&
                       slot.LlvmType != nullptr &&
                       slot.LlvmType->isIntegerTy(64),
                   "or const bit0 RDX parameter slot is not i64");
    }
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary rewrite =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *rewritten = module.getFunction("or_const_entry_rdx");
  ok &= expect(rewrite.RemainingBoundaryNodes == 0,
               "or const bit0 rewrite left boundary nodes");
  ok &= expect(rewrite.FallbackRegisterReads == 0,
               "or const bit0 generated fallback register reads");
  ok &= expect(rewritten != nullptr,
               "or const bit0 rewritten function missing");
  if (rewritten != nullptr) {
    ok &= expect(rewritten->arg_size() == 1,
                 "or const bit0 rewritten function lost RDX parameter");
    if (rewritten->arg_size() == 1) {
      ok &= expect(rewritten->getArg(0)->getType()->isIntegerTy(64),
                   "or const bit0 rewritten RDX parameter is not i64");
    }
    ok &= expect(countLoadsFromGlobal(*rewritten, rdx) == 0,
                 "or const bit0 left a raw RDX load");
    ok &= expect(!functionReadsRegisterGlobal(*rewritten, rdx),
                 "or const bit0 left an RDX load/partial_read");
    for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
              partial =
                  notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
        ok &= expect(partial->Global != rdx,
                     "or const bit0 emitted RDX partial_read/entry.gap_read");
      }
      ok &= expect(!call->getName().contains("RDX") ||
                       !call->getName().contains("gap_read"),
                   "or const bit0 emitted a named RDX gap_read");
    }
  }
  return ok &&
         verifyOk(module,
                  "module failed verifier after or const bit0 entry test");
}

// 负例 1：常量全 1 的 Or 全覆盖入口值，不向上暴露使用，MayUseEntryMask 为 0。
bool testLocalSsaEffectSummaryOrAllOnesKillsEntryUse() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-or-const-allones", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "or_allones_rdx_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "or_allones_entry_rdx",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    llvm::Value *masked = builder.CreateOr(
        entry, llvm::ConstantInt::get(i64Type, ~0ULL), "rdx.or.allones");
    builder.CreateStore(masked, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, "or_allones_entry_rdx");
  ok &= expect(functionFacts != nullptr, "or allones facts missing");
  if (functionFacts != nullptr) {
    auto regIt = functionFacts->Registers.find("RDX");
    ok &= expect(regIt != functionFacts->Registers.end(),
                 "or allones RDX facts missing");
    if (regIt != functionFacts->Registers.end()) {
      ok &= expect(localSsaMaskEquals(regIt->second.MayUseEntryMask, 0) &&
                       !regIt->second.MayUseEntry,
                   "or allones kept a nonzero RDX MayUseEntryMask");
      ok &= expect(regIt->second.RawMayUseEntryMask.getBitWidth() == 64 &&
                       localSsaMaskEquals(
                           regIt->second.RawMayUseEntryMask, 0),
                   "or allones kept a nonzero RDX RawMayUseEntryMask");
    }
  }
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary rewrite =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *rewritten = module.getFunction("or_allones_entry_rdx");
  ok &= expect(rewrite.RemainingBoundaryNodes == 0,
               "or allones rewrite left boundary nodes");
  // Phase 2 对被常量全覆盖的 Or 仍传播入口位，重写先物化一次 fallback
  // load，随后被 InstCombine 折叠删除；最终 IR 不得残留 RDX 读。
  ok &= expect(rewrite.FallbackRegisterReads == 1,
               "or allones fallback register read count mismatch");
  ok &= expect(rewritten != nullptr,
               "or allones rewritten function missing");
  if (rewritten != nullptr) {
    ok &= expect(rewritten->arg_size() == 0,
                 "or allones rewritten function gained a parameter");
    ok &= expect(countLoadsFromGlobal(*rewritten, rdx) == 0,
                 "or allones left a raw RDX load");
    ok &= expect(!functionReadsRegisterGlobal(*rewritten, rdx),
                 "or allones left an RDX load/partial_read");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after or allones entry test");
}

// 负例 2：高位分段入口 Entry(i56, offset=8) 经 `or i56 ..., 1` 存内存，
// 向上暴露使用仍从真正入口偏移 8 起算，bit 0 必须保持为 0（中段读不能
// 被伪造成 bit 0 起点）。
bool testLocalSsaEffectSummaryOrHighSegmentKeepsBitZeroClear() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-or-const-high-segment", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDX"});
  llvm::Type *i56Type = llvm::Type::getIntNTy(context, 56);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i56Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "or_high_segment_rdx_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage, "or_high_segment_entry_rdx",
      module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i56Type, 56, 8, nullptr, "RDX.entry.high");
    llvm::Value *merged =
        builder.CreateOr(entry, llvm::ConstantInt::get(i56Type, 1),
                         "rdx.or.high.segment");
    builder.CreateStore(merged, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, "or_high_segment_entry_rdx");
  ok &= expect(functionFacts != nullptr, "or high segment facts missing");
  if (functionFacts != nullptr) {
    auto regIt = functionFacts->Registers.find("RDX");
    ok &= expect(regIt != functionFacts->Registers.end(),
                 "or high segment RDX facts missing");
    if (regIt != functionFacts->Registers.end()) {
      ok &= expect(regIt->second.MayUseEntryMask.getBitWidth() == 64 &&
                       regIt->second.MayUseEntryMask[8] &&
                       !regIt->second.MayUseEntryMask[0] &&
                       localSsaMaskEquals(regIt->second.MayUseEntryMask,
                                          0xFFFFFFFFFFFFFF00ULL),
                   "or high segment fabricated RDX bit0 entry use");
      ok &= expect(regIt->second.RawMayUseEntryMask.getBitWidth() == 64 &&
                       !regIt->second.RawMayUseEntryMask[0] &&
                       localSsaMaskEquals(
                           regIt->second.RawMayUseEntryMask,
                           0xFFFFFFFFFFFFFF00ULL),
                   "or high segment fabricated RDX bit0 RawMayUseEntryMask");
    }
  }
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);
  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary rewrite =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *rewritten =
      module.getFunction("or_high_segment_entry_rdx");
  ok &= expect(rewrite.RemainingBoundaryNodes == 0,
               "or high segment rewrite left boundary nodes");
  ok &= expect(rewrite.FallbackRegisterReads == 1,
               "or high segment expected one partial_read fallback");
  ok &= expect(rewritten != nullptr,
               "or high segment rewritten function missing");
  if (rewritten != nullptr) {
    ok &= expect(rewritten->arg_size() == 0,
                 "or high segment fabricated an RDX parameter");
    ok &= expect(countLoadsFromGlobal(*rewritten, rdx) == 0,
                 "or high segment left a raw RDX load");
    ok &= expect(functionReadsRegisterGlobal(*rewritten, rdx),
                 "or high segment lost its partial_read RDX fallback");
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after or high segment entry test");
}

// 正例：真实 FUN_21ac5 形态——先 `and %rdx, 0x5BFFFFFFFFFFFFFE` 再
// `or disjoint ..., 0x2400000000000001`。低字节并非全部已知零（bit 1..7 仍
// 来自入口），属于从 bit 0 起算的标量位掩码操作，必须保留 bit-0 起点并恢复
// i64 %RDX.arg，不能退化成 RDX load/partial_read。
bool testLocalSsaEffectSummaryOrMaskedEntryKeepsEntryBitZero() {
  llvm::LLVMContext context;
  llvm::Module module("ssa-effect-or-masked-entry-bit0", context);
  module.setDataLayout("e-p:64:64");
  attachTestAbiWithInputs(module, {"RDX"});
  llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
  auto *voidType =
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
  llvm::GlobalVariable *rdx = createRegisterGlobal(module, "RDX");
  auto *sink = new llvm::GlobalVariable(
      module, i64Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
      "or_masked_entry_rdx_sink");
  llvm::Function *function = llvm::Function::Create(
      voidType, llvm::GlobalValue::InternalLinkage,
      "or_masked_entry_rdx", module);
  {
    llvm::IRBuilder<> builder(
        llvm::BasicBlock::Create(context, "entry", function));
    llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
        builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, rdx,
        i64Type, 64, 0, nullptr, "RDX.entry");
    llvm::Value *masked = builder.CreateAnd(
        entry, llvm::ConstantInt::get(i64Type, 0x5BFFFFFFFFFFFFFEULL),
        "rdx.and.lowbyte.live");
    llvm::Value *merged = builder.CreateOr(
        masked, llvm::ConstantInt::get(i64Type, 0x2400000000000001ULL),
        "rdx.or.disjoint", /*IsDisjoint=*/true);
    builder.CreateStore(merged, sink);
    builder.CreateRetVoid();
  }

  notdec::bin2llvm::RegisterUnitMap units =
      notdec::bin2llvm::collectRegisterUnits(module);
  notdec::bin2llvm::AbiFacts abi =
      notdec::bin2llvm::collectAbiFacts(module, units);
  notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
  std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
      notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                     options);
  bool ok = true;
  const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
      localSsaFunctionFacts(facts, "or_masked_entry_rdx");
  ok &= expect(functionFacts != nullptr,
               "or masked entry bit0 facts missing");
  if (functionFacts != nullptr) {
    auto regIt = functionFacts->Registers.find("RDX");
    ok &= expect(regIt != functionFacts->Registers.end(),
                 "or masked entry bit0 RDX facts missing");
    if (regIt != functionFacts->Registers.end()) {
      ok &= expect(regIt->second.MayUseEntryMask.getBitWidth() == 64 &&
                       regIt->second.MayUseEntryMask[0] &&
                       localSsaMaskEquals(regIt->second.MayUseEntryMask,
                                          ~0ULL),
                   "or masked entry stripped the RDX entry mask bit0");
      ok &= expect(regIt->second.RawMayUseEntryMask.getBitWidth() == 64 &&
                       regIt->second.RawMayUseEntryMask[0] &&
                       localSsaMaskEquals(
                           regIt->second.RawMayUseEntryMask, ~0ULL),
                   "or masked entry RawMayUseEntryMask lost bit0");
    }
  }
  notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
      module, facts, units, abi, options.IgnoredRegisters);

  notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
  notdec::bin2llvm::NativeRegisterDemandSummary demand =
      notdec::bin2llvm::runNativeRegisterDemandAnalysis(module, demandOptions);
  std::map<llvm::Function *, notdec::bin2llvm::SignatureShape> shapes =
      notdec::bin2llvm::buildDemandSignatureShapes(module, demand, units, abi);
  llvm::Function *shaped = module.getFunction("or_masked_entry_rdx");
  ok &= expect(shaped != nullptr,
               "or masked entry function missing after demand analysis");
  auto shapeIt = shaped == nullptr ? shapes.end() : shapes.find(shaped);
  ok &= expect(shapeIt != shapes.end(),
               "or masked entry demand shape missing");
  if (shapeIt != shapes.end()) {
    const notdec::bin2llvm::SignatureShape &shape = shapeIt->second;
    ok &= expect(shape.Params.size() == 1,
                 "or masked entry did not build one RDX parameter slot");
    if (shape.Params.size() == 1) {
      const notdec::bin2llvm::NativeSignatureSlot &slot = shape.Params.front();
      ok &= expect(slot.Unit != nullptr && slot.Unit->Name == "RDX" &&
                       slot.OffsetBits == 0 && slot.SizeBits == 64 &&
                       slot.LlvmType != nullptr &&
                       slot.LlvmType->isIntegerTy(64),
                   "or masked entry RDX parameter slot is not i64");
    }
  }

  notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary rewrite =
      notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *rewritten = module.getFunction("or_masked_entry_rdx");
  ok &= expect(rewrite.RemainingBoundaryNodes == 0,
               "or masked entry rewrite left boundary nodes");
  ok &= expect(rewrite.FallbackRegisterReads == 0,
               "or masked entry generated fallback register reads");
  ok &= expect(rewritten != nullptr,
               "or masked entry rewritten function missing");
  if (rewritten != nullptr) {
    ok &= expect(rewritten->arg_size() == 1,
                 "or masked entry lost its RDX parameter");
    if (rewritten->arg_size() == 1) {
      ok &= expect(rewritten->getArg(0)->getName() == "RDX.arg" &&
                       rewritten->getArg(0)->getType()->isIntegerTy(64),
                   "or masked entry did not build i64 %RDX.arg");
    }
    ok &= expect(countLoadsFromGlobal(*rewritten, rdx) == 0,
                 "or masked entry left a raw RDX load");
    ok &= expect(!functionReadsRegisterGlobal(*rewritten, rdx),
                 "or masked entry left an RDX load/partial_read");
    for (llvm::Instruction &inst : llvm::instructions(*rewritten)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<notdec::bin2llvm::NativeRegisterPartialReadInfo>
              partial =
                  notdec::bin2llvm::parseNativeRegisterPartialRead(*call)) {
        ok &= expect(partial->Global != rdx,
                     "or masked entry emitted RDX partial_read");
      }
      ok &= expect(!call->getName().contains("RDX") ||
                       !call->getName().contains("gap_read"),
                   "or masked entry emitted a named RDX gap_read");
    }
  }
  return ok && verifyOk(
                   module,
                   "module failed verifier after or masked entry test");
}

// 负例：低字节 [0:8) 在进入本 Or 前已被 `and ~0xFF` 全部清零，等价于
// partialWrite(i8 7, 0) 折叠后的子寄存器低字节覆写。无论 Or 常数是 7 还是
// 偶数 6，向上暴露使用都必须剔除已知零低字节，MayUseEntryMask 与
// RawMayUseEntryMask 的 bit 0 均为 0（低 8 位全 0）。
bool testLocalSsaEffectSummaryOrLowByteOverwriteClearsEntryBitZero() {
  for (uint64_t constant : {7ULL, 6ULL}) {
    llvm::LLVMContext context;
    llvm::Module module("ssa-effect-or-lowbyte-overwrite", context);
    module.setDataLayout("e-p:64:64");
    attachTestAbiWithInputs(module, {"RDI"});
    llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
    auto *sink = new llvm::GlobalVariable(
        module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "or_lowbyte_overwrite_r12_sink");
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage,
        "or_lowbyte_overwrite_r12", module);
    {
      llvm::IRBuilder<> builder(
          llvm::BasicBlock::Create(context, "entry", function));
      llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12,
          i64Type, 64, 0, nullptr, "R12.entry");
      llvm::Value *truncated =
          builder.CreateTrunc(entry, i32Type, "r12.entry.lo");
      llvm::Value *masked = builder.CreateAnd(
          truncated, llvm::ConstantInt::get(i32Type, 0xFFFFFF00U),
          "r12.lowbyte.clear");
      llvm::Value *merged = builder.CreateOr(
          masked, llvm::ConstantInt::get(i32Type, constant),
          "r12.lowbyte.or", /*IsDisjoint=*/true);
      builder.CreateStore(merged, sink);
      builder.CreateRetVoid();
    }

    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    notdec::bin2llvm::AbiFacts abi =
        notdec::bin2llvm::collectAbiFacts(module, units);
    notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
    std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
        notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                       options);
    bool ok = true;
    const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
        localSsaFunctionFacts(facts, "or_lowbyte_overwrite_r12");
    ok &= expect(functionFacts != nullptr,
                 "or lowbyte overwrite facts missing");
    if (functionFacts != nullptr) {
      auto regIt = functionFacts->Registers.find("R12");
      ok &= expect(regIt != functionFacts->Registers.end(),
                   "or lowbyte overwrite R12 facts missing");
      if (regIt != functionFacts->Registers.end()) {
        const llvm::APInt lowByte = llvm::APInt::getLowBitsSet(64, 8);
        ok &= expect(regIt->second.MayUseEntryMask.getBitWidth() == 64 &&
                         !regIt->second.MayUseEntryMask[0] &&
                         (regIt->second.MayUseEntryMask & lowByte).isZero() &&
                         localSsaMaskEquals(
                             regIt->second.MayUseEntryMask, 0xFFFFFF00ULL),
                     "or lowbyte overwrite MayUseEntryMask kept low byte");
        ok &= expect(
            regIt->second.RawMayUseEntryMask.getBitWidth() == 64 &&
                !regIt->second.RawMayUseEntryMask[0] &&
                (regIt->second.RawMayUseEntryMask & lowByte).isZero() &&
                localSsaMaskEquals(regIt->second.RawMayUseEntryMask,
                                   0xFFFFFF00ULL),
            "or lowbyte overwrite RawMayUseEntryMask kept low byte");
      }
    }
    notdec::bin2llvm::attachLocalSsaEffectSummaryMetadata(
        module, facts, units, abi, options.IgnoredRegisters);

    notdec::bin2llvm::NativeRegisterDemandOptions demandOptions;
    notdec::bin2llvm::NativeRegisterDemandSummary demand =
        notdec::bin2llvm::runNativeRegisterDemandAnalysis(module,
                                                          demandOptions);
    std::map<llvm::Function *, notdec::bin2llvm::SignatureShape> shapes =
        notdec::bin2llvm::buildDemandSignatureShapes(module, demand, units,
                                                     abi);
    llvm::Function *shaped = module.getFunction("or_lowbyte_overwrite_r12");
    ok &= expect(shaped != nullptr,
                 "or lowbyte overwrite function missing after demand");
    auto shapeIt = shaped == nullptr ? shapes.end() : shapes.find(shaped);
    ok &= expect(shapeIt != shapes.end(),
                 "or lowbyte overwrite demand shape missing");
    if (shapeIt != shapes.end()) {
      ok &= expect(shapeIt->second.Params.empty(),
                   "or lowbyte overwrite built an R12 parameter");
    }

    notdec::bin2llvm::NativeRegisterInterfaceRewriteSummary rewrite =
        notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
    llvm::Function *rewritten =
        module.getFunction("or_lowbyte_overwrite_r12");
    ok &= expect(rewrite.RemainingBoundaryNodes == 0,
                 "or lowbyte overwrite rewrite left boundary nodes");
    ok &= expect(rewrite.FallbackRegisterReads == 1,
                 "or lowbyte overwrite lost its R12 partial_read fallback");
    ok &= expect(rewritten != nullptr,
                 "or lowbyte overwrite rewritten function missing");
    if (rewritten != nullptr) {
      ok &= expect(rewritten->arg_size() == 0,
                   "or lowbyte overwrite created an R12 parameter");
      ok &= expect(countLoadsFromGlobal(*rewritten, r12) == 0,
                   "or lowbyte overwrite left a raw R12 load");
      ok &= expect(functionReadsRegisterGlobal(*rewritten, r12),
                   "or lowbyte overwrite lost its R12 partial_read fallback");
    }
    ok &= verifyOk(
        module,
        "module failed verifier after or lowbyte overwrite test");
    if (!ok) {
      return false;
    }
  }
  return true;
}

// 边界负例：常量 Or 统一按 dead = selfZero | c 判定已知零覆盖。
// (a) 无前置 and 的 `or (trunc %R12.entry), 0xFF` 仍需剔除已知零低字节；
// (b) 高位常量叠加低字节已知零时同时剔除低字节与 Or 常量位；
// (c) `and ~0xFF` 与 `or 0xFFFFFF00` 全常量覆盖入口值时不向上暴露使用。
bool testLocalSsaEffectSummaryOrConstantBoundaryNegativeCases() {
  struct BoundaryCase {
    const char *Name;
    bool HasAnd;
    uint32_t OrConstant;
    uint64_t ExpectedMask;
    const char *Label;
  };
  const BoundaryCase cases[] = {
      {"or_no_and_lowbyte_r12", false, 0xFFU, 0xFFFFFF00ULL,
       "or no-and lowbyte"},
      {"or_high_const_lowbyte_zero_r12", true, 0x00000100U, 0xFFFFFE00ULL,
       "or high const lowbyte zero"},
      {"or_all_constant_cover_r12", true, 0xFFFFFF00U, 0ULL,
       "or all constant cover"},
  };
  for (const BoundaryCase &testCase : cases) {
    llvm::LLVMContext context;
    llvm::Module module("ssa-effect-or-boundary-negative", context);
    module.setDataLayout("e-p:64:64");
    attachTestAbiWithInputs(module, {"RDI"});
    llvm::Type *i32Type = llvm::Type::getInt32Ty(context);
    llvm::Type *i64Type = llvm::Type::getInt64Ty(context);
    auto *voidType =
        llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false);
    llvm::GlobalVariable *r12 = createRegisterGlobal(module, "R12");
    auto *sink = new llvm::GlobalVariable(
        module, i32Type, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "or_boundary_r12_sink");
    llvm::Function *function = llvm::Function::Create(
        voidType, llvm::GlobalValue::InternalLinkage, testCase.Name, module);
    {
      llvm::IRBuilder<> builder(
          llvm::BasicBlock::Create(context, "entry", function));
      llvm::Value *entry = notdec::bin2llvm::createNativeRegisterBoundary(
          builder, notdec::bin2llvm::NativeRegisterBoundaryKind::Entry, r12,
          i64Type, 64, 0, nullptr, "R12.entry");
      llvm::Value *truncated =
          builder.CreateTrunc(entry, i32Type, "r12.entry.lo");
      llvm::Value *base = truncated;
      if (testCase.HasAnd) {
        base = builder.CreateAnd(
            truncated, llvm::ConstantInt::get(i32Type, 0xFFFFFF00U),
            "r12.lowbyte.clear");
      }
      llvm::Value *merged = builder.CreateOr(
          base, llvm::ConstantInt::get(i32Type, testCase.OrConstant),
          "r12.or.const");
      builder.CreateStore(merged, sink);
      builder.CreateRetVoid();
    }

    notdec::bin2llvm::RegisterUnitMap units =
        notdec::bin2llvm::collectRegisterUnits(module);
    notdec::bin2llvm::AbiFacts abi =
        notdec::bin2llvm::collectAbiFacts(module, units);
    notdec::bin2llvm::LocalSsaEffectSummaryOptions options;
    std::map<llvm::Function *, notdec::bin2llvm::FunctionSummaryFacts> facts =
        notdec::bin2llvm::computeLocalSsaEffectSummary(module, units, abi,
                                                       options);
    bool ok = true;
    std::string label = testCase.Label;
    const notdec::bin2llvm::FunctionSummaryFacts *functionFacts =
        localSsaFunctionFacts(facts, testCase.Name);
    ok &= expect(functionFacts != nullptr,
                 (label + " facts missing").c_str());
    if (functionFacts != nullptr) {
      auto regIt = functionFacts->Registers.find("R12");
      ok &= expect(regIt != functionFacts->Registers.end(),
                   (label + " R12 facts missing").c_str());
      if (regIt != functionFacts->Registers.end()) {
        ok &= expect(
            regIt->second.MayUseEntryMask.getBitWidth() == 64 &&
                localSsaMaskEquals(regIt->second.MayUseEntryMask,
                                   testCase.ExpectedMask),
            (label + " MayUseEntryMask mismatch").c_str());
        ok &= expect(
            regIt->second.RawMayUseEntryMask.getBitWidth() == 64 &&
                localSsaMaskEquals(regIt->second.RawMayUseEntryMask,
                                   testCase.ExpectedMask),
            (label + " RawMayUseEntryMask mismatch").c_str());
        if (testCase.ExpectedMask == 0) {
          ok &= expect(!regIt->second.MayUseEntry,
                       (label + " kept MayUseEntry").c_str());
        } else {
          ok &= expect(!regIt->second.MayUseEntryMask[0] &&
                           !regIt->second.RawMayUseEntryMask[0],
                       (label + " fabricated bit0 entry use").c_str());
        }
      }
    }
    ok &= verifyOk(
        module,
        (label + " module failed verifier").c_str());
    if (!ok) {
      return false;
    }
  }
  return true;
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
  ok &= testCanonicalizeMixedPointerPhiLoad();
  ok &= testCanonicalizeMixedPointerPhiLoadAfterCall();
  ok &= testCanonicalizeMixedDereferenceableSelectLoad();
  ok &= testMixedPointerPhiCriticalEdgeNotHoisted();
  ok &= testMixedPointerPhiSideEffectBeforeLoadNotHoisted();
  ok &= testMixedSelectUnknownPointerNotSpeculated();
  ok &= testMixedPointerPhiVolatileAtomicNotCanonicalized();
  ok &= testMixedPointerPhiSwitchDuplicatePredDedup();
  ok &= testMixedPointerPhiInvokePredecessorRejected();
  ok &= testMixedPointerPhiCallBrPredecessorRejected();
  ok &= testMixedPointerPhiRegisterCriticalEdgeRejected();
  ok &= testMixedPointerPhiDivisionBeforeLoadRejected();
  ok &= testCanonicalizeRegisterPointerPhiLoadAcrossOtherRegisterAccesses();
  ok &= testRegisterPointerPhiLoadAcrossIncomingStoreRejected();
  ok &= testRegisterPointerPhiLoadAcrossUnknownStoreOrCallRejected();
  ok &= testMixedSelectInsufficientRegisterAlignmentNotSplit();
  ok &= testMixedSelectExternWeakRegisterNotSplit();
  ok &= testCanonicalizeMixedPhiSelectIncomingWorklist();
  ok &= testCanonicalizeMixedPhiNestedSelectIncomingWorklist();
  ok &= testPureExternalThunkDirectCallsForwarded();
  ok &= testPreservedOrAddressTakenExternalThunkKept();
  ok &= testNonPureWrapperNotForwarded();
  ok &= testPureExternalThunkToNoReturnTruncatesCaller();
  ok &= testConditionalNoReturnErrorNonZeroTruncates();
  ok &= testConditionalNoReturnErrorAtLinePartialWriteTruncates();
  ok &= testConditionalNoReturnErrorZeroStatusKeepsCode();
  ok &= testConditionalNoReturnErrorDynamicStatusKeepsCode();
  ok &= testConditionalNoReturnErrorHelperCallBlocksTruncation();
  ok &= testLocalX87St0CallOutAndExit();
  ok &= testConditionalNoReturnErrorAcrossCmovDiamondTruncates();
  ok &= testConditionalNoReturnErrorMixedPredecessorStatusKeepsCode();
  ok &= testConditionalNoReturnErrorHelperCallOnOneBranchKeepsCode();
  ok &= testCorrelatedEntryPhiThreadingLoad();
  ok &= testCorrelatedEntryPhiThreadingSsa();
  ok &= testCorrelatedEntryPhiThreadingStoreBlocked();
  ok &= testCorrelatedEntryPhiThreadingInconsistentPred();
  ok &= testCorrelatedEntryPhiThreadingCrossBlockLoadWithStoreBlocked();
  ok &= testCorrelatedEntryPhiThreadingLoopBackDominance();
  ok &= testLow32PartialWriteDoesNotSplitLoopPhi();
  ok &= testScalarPartialReadDoesNotSplitLoopPhi();
  ok &= testPairedLow32AndHigh32ZeroPartialWriteFoldsToFullStore();
  ok &= testLocalCommonExtractSourceRecovery();
  ok &= testLocalCommonExtractSourceZeroExtend();
  ok &= testLocalCommonExtractSourceNegativeCases();
  ok &= testLocalFpcrSysRegCanonicalization();
  ok &= testLocalFpsrAndMxcsrSysRegCanonicalization();
  ok &= testLocalFpcrPartialBitOps();
  ok &= testLocalFpcrSubWidthStoreReadModifyWrite();
  ok &= testLocalFpcrEscapingUseSkipped();
  ok &= testLocalLargeBasicBlockOrdering();
  ok &= testDominatedBitscanZeroGuardPrime2Chain();
  ok &= testDominatedBitscanZeroGuardDirectDominance();
  ok &= testDominatedBitscanZeroGuardNegativeCases();
  ok &= testDominatedBitscanZeroGuardKeepsSharedCmpUses();
  ok &= testDominatedBitscanZeroGuardLoopHeaderNoLeak();
  ok &= testLocalSsaEffectSummaryBasicDefAndPassthrough();
  ok &= testLocalSsaEffectSummaryPartialWriteAndBranchMerge();
  ok &= testLocalSsaEffectSummaryCalleeSavedFrameSaveRestoreNotEntryUse();
  ok &= testLocalSsaEffectSummaryRecursiveSccAndTransitiveMayUseEntry();
  ok &= testLocalSsaEffectSummaryExternalCallClobberAndNoReturn();
  ok &= testQuickRegisterPreScanModRefAndRecursiveScc();
  ok &= testLocalSsaExternalCallsiteEvidenceOriginClassification();
  ok &= testLocalSsaExternalCallsiteEvidenceDrivesInferExternalAndIndirect();
  ok &= testLocalSsaEvidenceExplicitCopyZeroExtendExternalCall();
  ok &= testLocalSsaEvidenceExplicitCopyZeroExtendIndirectCall();
  ok &= testLocalSsaEvidenceExplicitCopyZeroExtendGuards();
  ok &= testIndirectCallTargetRegisterMarkedConsumedLocal();
  ok &= testIndirectCallExplicitCopyTargetMarkedConsumedLocal();
  ok &= testIndirectCallVtableChainIntermediateMarkedConsumedLocal();
  ok &= testIndirectCallTypeSlotChainIntermediateMarkedConsumedLocal();
  ok &= testIndirectCallVtableChainBitReassembledTargetConsumedLocal();
  ok &= testIndirectCallVtableChainMultiSegmentBitReassemblyConsumedLocal();
  ok &= testLossyBitReassemblyNotPeeledOrConsumedLocal();
  ok &= testMixedSourceBitReassemblyNotPeeledOrConsumedLocal();
  ok &= testSingleLevelBitReassembledCallbackNotVcall();
  ok &= testLossyZextTruncSlotTargetNotConsumedLocal();
  ok &= testPeelLosslessBitReassemblyBoundsAndLeaves();
  ok &= testIndirectCallVtableChainSlot0BitReassembledConsumedLocal();
  ok &= testIndirectCallBitReassembledBareTargetSlotConsumedLocal();
  ok &=
      testIndirectCallTwoLevelVcallBitReassembledReceiverInferredFromEntry();
  ok &= testSiblingDevirtTargetWithDominatingEqNeCmpMarkedConsumedLocal();
  ok &= testOrdinaryComparedArgumentNotMarkedConsumedLocal();
  ok &= testConsumedLocalChainIntermediateBeforeUnconsumedTailNotTruncated();
  ok &= testIndirectCallTablePointerArgumentWithNoEntryGapNotConsumedLocal();
  ok &= testDerivedAndLshValueSiblingDevirtNotMarkedConsumedLocal();
  ok &= testNullCompareWithSiblingIndirectCallNotMarkedConsumedLocal();
  ok &= testSingleLevelCallbackNotMarkedConsumedLocal();
  ok &= testNonDominatingCompareNotMarkedConsumedLocal();
  ok &= testIndirectCrossGapDeadZeroPhiConsumedLocal();
  ok &= testIndirectCrossGapNonZeroGuardedPhiNotConsumedLocal();
  ok &= testIndirectCrossGapBranchGuardLocalConsumedLocal();
  ok &= testIndirectCrossGapBranchGuardRangeConsumedLocal();
  ok &= testIndirectCrossGapBranchGuardDisabledInSoundMode();
  ok &= testIndirectCrossGapBranchGuardNoGapNotConsumedLocal();
  ok &= testIndirectCrossGapBranchGuardWithStoreReuseNotConsumedLocal();
  ok &= testIndirectCrossGapBranchGuardWithDirectCallReuseNotConsumedLocal();
  ok &= testIndirectCrossGapConstantArgumentNotConsumedLocal();
  ok &= testIndirectCrossGapDeadZeroPhiStoreReuseNotConsumedLocal();
  ok &= testIndirectCrossGapCompareResultStoreEscapeNotConsumedLocal();
  ok &= testIndirectCrossGapCtpopStoreEscapeNotConsumedLocal();
  ok &= testIndirectCrossGapDefinitionFeedsOtherSlotCallInNotConsumedLocal();
  ok &= testIndirectCrossGapMultiSegmentAllZeroNotConsumedLocal();
  ok &= testIndirectCrossGapMultiSegmentOneSegmentFailsNotConsumedLocal();
  ok &= testIndirectCrossGapDeadZeroPhiTruncatedGuardNotConsumedLocal();
  ok &= testIndirectCrossGapHelperCallEscapeNotConsumedLocal();
  ok &= testIndirectCrossGapInsertBitsZeroExtendGuardConsumedLocal();
  ok &= testIndirectCrossGapDisjointSiblingReuseConsumedLocal();
  ok &= testIndirectCrossGapReachableSiblingReuseNotConsumedLocal();
  ok &= testPruneUnselectedLocalCallInsRemovesOnlyExtraSlots();
  ok &= testV7SingleEngineEndToEndInternalAndExternalCalls();
  ok &= testV7SingleEngineEndToEndIndirectAndFloatArgs();
  ok &= testLocalSsaEffectSummaryLShrSplitNotEntryUse();
  ok &= testLocalSsaEffectSummaryNativeFrameKeepNotEscape();
  ok &= testV7SingleEngineFloatConstantWriteDoesNotLeakAcrossFunctions();
  ok &= testLocalSsaStackArgMetadataRecoveryAndCrossBlock();
  ok &= testLocalSsaEffectSummarySplit32RestoreNotEntryUse();
  ok &= testV7SingleEngineExplicitCopyPreservesArgument();
  ok &= testLocalSsaEffectSummarySkipsCallsiteSpOwner();
  ok &= testLocalSsaEffectSummaryTailCallRestoreNotEntryUse();
  ok &= testV7SingleEngineKnownVarArgPrunesUntouchedTailSlot();
  ok &= testV7SingleEngineRangeSplitUntouchedRdxNotCallerInput();
  ok &= testV7SingleEngineTwoVarArgCallsDoNotAmplifyUntouchedTail();
  ok &= testLocalSsaEffectSummaryFramePointerPtrToIntCallInNotEscape();
  ok &= testLocalSsaEffectSummarySelectBothArmsUseEntry();
  ok &= testLocalSsaEffectSummaryDisjointOrFrameRestore();
  ok &= testLocalSsaEffectSummaryOrConstantKeepsEntryBitZero();
  ok &= testLocalSsaEffectSummaryOrAllOnesKillsEntryUse();
  ok &= testLocalSsaEffectSummaryOrHighSegmentKeepsBitZeroClear();
  ok &= testLocalSsaEffectSummaryOrMaskedEntryKeepsEntryBitZero();
  ok &= testLocalSsaEffectSummaryOrLowByteOverwriteClearsEntryBitZero();
  ok &= testLocalSsaEffectSummaryOrConstantBoundaryNegativeCases();
  ok &= testDerivedInternalNoReturnSingleLayerTruncatesAndPreserves();
  ok &= testDerivedInternalNoReturnMultiLayerTruncates();
  ok &= testDerivedInternalNoReturnNegativeKeepsReturnPaths();
  ok &= testTruncateKnownAndDerivedNoReturnCallsIdempotent();
  ok &= testLocalSsaEffectSummaryDeepMutuallyRecursiveSccConverges();
  ok &= testLocalSsaEffectSummaryExitOriginNonAbiClobber();
  ok &= testLocalSsaEffectSummaryExitOriginNonFloatClobber();
  ok &= testLocalSsaEffectSummaryExitOriginSecondaryIntClobber();
  ok &= testLocalSsaEffectSummaryExitOriginSecondaryIntI386I64Return();
  ok &= testLocalSsaEffectSummaryExitOriginSecondaryIntAArch64DivTi3Return();
  ok &= testLocalSsaEffectSummaryExitOriginSecondaryIntArityOnlyPrototype();
  ok &= testLocalSsaEffectSummaryExitOriginSecondaryIntNoReturnPrototype();
  ok &= testKnownVarArgTailDropsTrailingConsumedLocal();
  ok &= testKnownVarArgTailKeepsConsumedLocalBeforeNewTail();
  ok &= testKnownVarArgTailKeepsIndependentComputedValue();
  ok &= testEndAlignedNarrowPartialReadCoveringPrecision();
  ok &= testEndAlignedNarrowReadAfterPartialWriteRange();
  ok &= testLocalVectorRegisterLoadStoreCanonicalization();
  ok &= testLocalVectorRegisterCrossBlockPhi();
  ok &= testLocalVectorRegisterCanonicalizationNegativeCases();
  ok &= testLocalVectorRegisterAdditionalPositiveTypes();
  ok &= testLocalVectorRegisterMetadataSafety();
  ok &= testLocalVectorRegisterPointerPhiAndSelectLoads();
  ok &= testLocalVectorRegisterMixedPointerSelectRejected();
  ok &= testLocalVectorRegisterMixedPointerPhiRejected();
  ok &= testFloatCrossGapSpilledBitcastConsumedLocal();
  ok &= testFloatCrossGapSpilledIndirectFloat32ConsumedLocal();
  ok &= testFloatCrossGapSpilledCrossBlockDominatedStoreConsumedLocal();
  ok &= testFloatCrossGapSpilledDownwardFreezeBitcastConsumedLocal();
  ok &= testFloatCrossGapNoGapSpilledArgumentNotConsumedLocal();
  ok &= testFloatCrossGapContinuousLocalPrefixSpillNotConsumedLocal();
  ok &= testFloatCrossGapCallerInputGapSpillNotConsumedLocal();
  ok &= testFloatCrossGapOrdinaryRamOrNonDominatingStoreNotConsumedLocal();
  ok &= testFloatCrossGapSpillDisabledInSoundMode();
  ok &= testFloatCrossGapUnreachableCallBlockStoreNotConsumedLocal();
  ok &= testFloatCrossGapConstantDerivedValueNotConsumedLocal();
  ok &= testFloatCrossGapNonByteAlignedLShrNotConsumedLocal();
  ok &= testFloatCrossGapConsumedPreviousEntryNotUntouchedGap();
  ok &= testFloatCrossGapByteAlignedLShrEntryBoundaryNotConsumedLocal();
  ok &= testFloatCrossGapRenamedNativeFrameSpillConsumedLocal();
  return ok ? 0 : 1;
}
