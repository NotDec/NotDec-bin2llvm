#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/discovery/NativeAnalysis.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/link/NativeAddressResolver.h"
#include "notdec-bin2llvm/link/NativeLinkedImage.h"
#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"
#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"
#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <LIEF/ELF/enums.hpp>
#include <LIEF/PE/Binary.hpp>
#include <LIEF/PE/Header.hpp>
#include <LIEF/PE/OptionalHeader.hpp>
#include <LIEF/PE/Parser.hpp>
#include <LIEF/PE/Section.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {

using namespace notdec::bin2llvm;

int PassedChecks = 0;
int FailedChecks = 0;

bool check(bool condition, const std::string &label) {
  if (condition) {
    ++PassedChecks;
    std::cout << "PASS: " << label << '\n';
    return true;
  }
  ++FailedChecks;
  std::cerr << "FAIL: " << label << '\n';
  return false;
}

bool hasParamRegister(const std::vector<NativeAbiParamEntry> &entries,
                      const std::string &name) {
  for (const NativeAbiParamEntry &entry : entries) {
    if (entry.Storage.Kind == NativeAbiStorageKind::Register &&
        entry.Storage.Name == name) {
      return true;
    }
  }
  return false;
}

bool hasEffectRegister(const NativeAbiSpec &abi, NativeAbiEffectKind kind,
                       const std::string &name) {
  for (const NativeAbiEffect &effect : abi.Effects) {
    if (effect.Kind == kind &&
        effect.Storage.Kind == NativeAbiStorageKind::Register &&
        effect.Storage.Name == name) {
      return true;
    }
  }
  return false;
}

bool testWin64Cspec(const std::string &winCspecPath,
                    const std::string &sysvCspecPath) {
  std::string errorMessage;
  std::optional<NativeAbiSpec> winAbi =
      parseGhidraCspecDefaultAbi(winCspecPath, errorMessage);
  if (!check(winAbi.has_value(),
             "parse x86-64-win.cspec: " + errorMessage)) {
    return false;
  }
  check(winAbi->StackPointerRegister == "RSP",
        "Win64 cspec stack pointer is RSP");
  check(isX86_64Win64Abi(*winAbi), "Win64 cspec is detected as Win64 ABI");
  check(!isX86_64SysVAbi(*winAbi), "Win64 cspec is not detected as SysV ABI");
  check(hasParamRegister(winAbi->Inputs, "RCX"),
        "Win64 cspec has RCX integer input");
  check(hasParamRegister(winAbi->Inputs, "RDX"),
        "Win64 cspec has RDX integer input");
  check(hasParamRegister(winAbi->Inputs, "R8"),
        "Win64 cspec has R8 integer input");
  check(hasParamRegister(winAbi->Inputs, "R9"),
        "Win64 cspec has R9 integer input");
  check(!hasParamRegister(winAbi->Inputs, "RDI"),
        "Win64 cspec has no RDI integer input");
  check(!hasParamRegister(winAbi->Inputs, "RSI"),
        "Win64 cspec has no RSI integer input");
  check(hasEffectRegister(*winAbi, NativeAbiEffectKind::Unaffected, "RDI"),
        "Win64 cspec marks RDI unaffected");
  check(hasEffectRegister(*winAbi, NativeAbiEffectKind::Unaffected, "RSI"),
        "Win64 cspec marks RSI unaffected");
  check(hasParamRegister(winAbi->Outputs, "RAX"),
        "Win64 cspec has RAX output");

  llvm::LLVMContext context;
  llvm::Module module("native-pe-win64-cspec-test", context);
  attachNativeAbiMetadata(module, *winAbi);
  std::optional<NativeAbiSpec> roundTrip = readNativeAbiMetadata(module);
  check(roundTrip.has_value() && isX86_64Win64Abi(*roundTrip),
        "Win64 ABI metadata round-trips through the module");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 ABI metadata module verifies");

  std::string sysvError;
  std::optional<NativeAbiSpec> sysvAbi =
      parseGhidraCspecDefaultAbi(sysvCspecPath, sysvError);
  if (!check(sysvAbi.has_value(),
             "parse x86-64-gcc.cspec: " + sysvError)) {
    return false;
  }
  check(isX86_64SysVAbi(*sysvAbi),
        "SysV cspec is detected as x86-64 SysV ABI");
  check(!isX86_64Win64Abi(*sysvAbi),
        "SysV cspec is not detected as Win64 ABI");
  return true;
}

bool testHelloPeImage(const std::string &helloPath) {
  std::unique_ptr<LIEF::PE::Binary> binary =
      LIEF::PE::Parser::parse(helloPath);
  if (!check(binary != nullptr, "parse hello.exe with LIEF PE parser")) {
    return false;
  }
  const uint64_t imageBase = binary->optional_header().imagebase();
  check(imageBase == 0x140000000ull, "hello.exe image base is 0x140000000");

  NativeLinkedImage image = NativeLinkedImage::build(*binary);
  check(image.format() == NativeBinaryFormat::Pe,
        "NativeLinkedImage format is Pe");
  check(image.pointerSize() == 8, "NativeLinkedImage pointer size is 8");
  check(image.arch() == LIEF::ELF::ARCH::X86_64,
        "NativeLinkedImage arch is X86_64");
  check(image.binaryKind() == NativeBinaryKind::Executable,
        "hello.exe is an Executable (not a DLL)");
  check(image.startupHooks().EntryPoint ==
            imageBase + binary->optional_header().addressof_entrypoint(),
        "PE entry point is imagebase + addressof_entrypoint");
  check(image.startupHooks().EntryPoint == 0x140001278ull,
        "hello.exe entry point is 0x140001278");
  check(image.findSection(".text") != nullptr,
        "PE linked image contains .text section");
  if (const NativeLinkedSection *text = image.findSection(".text")) {
    check(text->Executable && text->Alloc,
          ".text section is executable and allocated");
    check(text->Address ==
              imageBase +
                  binary->get_section(".text")->virtual_address(),
          ".text section VA is imagebase + RVA");
  }

  const NativeRelocatedSlot *putsSlot = nullptr;
  for (const NativeRelocatedSlot &slot : image.relocations()) {
    if (slot.SymbolName == "puts") {
      putsSlot = &slot;
      break;
    }
  }
  if (!check(putsSlot != nullptr, "PE linked image has puts IAT relocation")) {
    return false;
  }
  constexpr uint64_t kPutsIatSlot = 0x140002178ull;
  check(putsSlot->SlotAddress == kPutsIatSlot,
        "puts IAT slot VA uses RVA + imagebase (0x140002178)");
  check(putsSlot->Kind == NativeRelocationKind::GlobDat,
        "puts IAT slot kind is GlobDat");
  check(putsSlot->Status == "external",
        "puts IAT slot status is external");
  check(putsSlot->SymbolIsFunction, "puts IAT slot is a function symbol");
  check(putsSlot->IsRelroImmutable, "puts IAT slot is marked relro immutable");
  check(putsSlot->TargetEntityId.has_value(),
        "puts IAT slot targets an entity");
  if (putsSlot->TargetEntityId) {
    check(*putsSlot->TargetEntityId < image.entities().size() &&
              image.entities()[*putsSlot->TargetEntityId].Kind ==
                  NativeEntityKind::ExternalFunction &&
              image.entities()[*putsSlot->TargetEntityId].Name == "puts",
          "puts IAT slot entity is ExternalFunction puts");
  }

  NativeProgramState state(*binary);
  check(state.isPe() && !state.isElf(),
        "NativeProgramState PE constructor sets isPe()");
  check(state.peBinary() == binary.get() && state.elfBinary() == nullptr,
        "NativeProgramState exposes PE binary and null ELF binary");
  check(state.pointerSize() == 8, "PE NativeProgramState pointer size is 8");
  check(state.arch() == LIEF::ELF::ARCH::X86_64,
        "PE NativeProgramState arch is X86_64");
  std::optional<NativeElfArchitectureSpec> archSpec =
      state.architectureSpec();
  check(archSpec.has_value() &&
            archSpec->ProcessorDir == "x86" &&
            archSpec->SlaFileName == "x86-64.sla" &&
            archSpec->PspecFileName == "x86-64.pspec" &&
            archSpec->CspecFileName == "x86-64-win.cspec",
        "PE architectureSpec selects x86-64-win.cspec");

  NativeAnalysisManager manager;
  manager.addAnalyzer(createElfLoadAnalyzer());
  manager.addAnalyzer(createRelocationPltAnalyzer());
  manager.addAnalyzer(createElfSymbolAnalyzer());
  manager.run(state);
  check(!state.relocations().empty(),
        "PE discovery imports IAT relocations without ELF binary");
  check(state.sourceCounts().count("pe-pdata") != 0 &&
            state.sourceCounts().at("pe-pdata") > 0,
        "PE discovery parses .pdata into pe-pdata function seeds");
  auto pdataSeed = state.functionSeeds().find(0x140001000ull);
  check(pdataSeed != state.functionSeeds().end() &&
            pdataSeed->second.RangeStart == 0x140001000ull &&
            pdataSeed->second.RangeEnd == 0x140001018ull &&
            pdataSeed->second.RangeSource == "pe-pdata",
        "first .pdata RUNTIME_FUNCTION becomes a pe-pdata seed range");

  NativeAddressResolver resolver =
      buildNativeAddressResolver(state, /*skipRuntimeFunctions=*/false);
  check(resolver.indirectExternalFunctionSlots().count(kPutsIatSlot) == 1,
        "resolver registers puts IAT slot as indirect external function slot");
  ResolvedIndirectSlot indirect = resolver.resolveIndirectSlot(kPutsIatSlot);
  check(indirect.SlotKind == ResolvedIndirectSlot::Kind::ExternalFunction &&
            indirect.Name == "puts",
        "resolver resolves puts IAT slot to external function puts");
  ResolvedMemorySlot memorySlot =
      resolver.resolveStaticMemory(kPutsIatSlot, 8, /*isWrite=*/false);
  check(memorySlot.SlotKind == ResolvedMemorySlot::Kind::GotExternalFunction &&
            memorySlot.Name == "puts" && memorySlot.IsRelroImmutable,
        "resolver static memory resolves puts IAT slot as immutable GOT "
        "external function");
  return true;
}

llvm::GlobalVariable *createTestRegisterGlobal(llvm::Module &module,
                                               const std::string &name) {
  llvm::LLVMContext &context = module.getContext();
  auto *global = new llvm::GlobalVariable(
      module, llvm::Type::getInt64Ty(context), false,
      llvm::GlobalValue::ExternalLinkage, nullptr, name);
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "space=register"),
      llvm::MDString::get(context, "offset=0"),
      llvm::MDString::get(context, "size=8"),
      llvm::MDString::get(context, "name=" + name),
  };
  global->setMetadata("notdec.register", llvm::MDNode::get(context, fields));
  return global;
}

llvm::AllocaInst *findAllocaByName(llvm::Function &function,
                                   llvm::StringRef name) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName() == name) {
      return alloca;
    }
  }
  return nullptr;
}

bool hasShadowAlloca(llvm::Function &function) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca != nullptr && alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.shadow")) {
      return true;
    }
  }
  return false;
}

bool hasRegisterRead(llvm::Function &function,
                     llvm::GlobalVariable *registerGlobal) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (load->getPointerOperand()->stripPointerCasts() == registerGlobal) {
        return true;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    if (call == nullptr || call->arg_size() == 0) {
      continue;
    }
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr &&
        callee->getName().starts_with("notdec.partial_read.") &&
        call->getArgOperand(0)->stripPointerCasts() == registerGlobal) {
      return true;
    }
  }
  return false;
}

bool testWin64ShadowSpaceLocalization(const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 shadow test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-shadow-space", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createTestRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rbx = createTestRegisterGlobal(module, "RBX");
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rax = createTestRegisterGlobal(module, "RAX");
  llvm::Function *externalSink = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::ExternalLinkage, "ShadowExternalSink", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "shadow_frame_test", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspValue = builder.CreateLoad(i64, rsp, "rsp");
  llvm::Value *addr8 =
      builder.CreateAdd(rspValue, llvm::ConstantInt::get(i64, 8), "addr8");
  llvm::Value *ptr8 = builder.CreateIntToPtr(addr8, ptrTy, "ptr8");
  builder.CreateStore(llvm::ConstantInt::get(i64, 0), ptr8);
  // Escape [RSP+8] through the Win64 first-argument register slot, like a
  // lifted call to GetSystemTimeAsFileTime.
  builder.CreateStore(addr8, rcx);
  builder.CreateCall(externalSink);
  llvm::Value *loaded8 = builder.CreateLoad(i64, ptr8, "loaded8");
  builder.CreateStore(loaded8, rax);
  // Save RBX into [RSP+24]; this slot must stay isolated from the escaping
  // [RSP+8] bucket.
  llvm::Value *rbxValue = builder.CreateLoad(i64, rbx, "rbx");
  llvm::Value *addr24 =
      builder.CreateAdd(rspValue, llvm::ConstantInt::get(i64, 24), "addr24");
  llvm::Value *ptr24 = builder.CreateIntToPtr(addr24, ptrTy, "ptr24");
  builder.CreateStore(rbxValue, ptr24);
  builder.CreateBr(exit);
  builder.SetInsertPoint(exit);
  llvm::Value *rspExit = builder.CreateLoad(i64, rsp, "rsp.exit");
  llvm::Value *addr24Exit = builder.CreateAdd(
      rspExit, llvm::ConstantInt::get(i64, 24), "addr24.exit");
  llvm::Value *ptr24Exit =
      builder.CreateIntToPtr(addr24Exit, ptrTy, "ptr24.exit");
  llvm::Value *saved = builder.CreateLoad(i64, ptr24Exit, "saved");
  builder.CreateStore(saved, rbx);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  llvm::AllocaInst *shadow8 =
      findAllocaByName(*function, "notdec_stack.shadow.8");
  llvm::AllocaInst *shadow24 =
      findAllocaByName(*function, "notdec_stack.shadow.24");
  check(shadow8 != nullptr, "Win64 [RSP+8] gets shadow.8 alloca");
  check(shadow24 != nullptr, "Win64 [RSP+24] gets shadow.24 alloca");
  check(shadow8 != nullptr && shadow24 != nullptr && shadow8 != shadow24,
        "Win64 shadow buckets are independent allocas");
  check(findAllocaByName(*function, "notdec_stack.shadow") == nullptr,
        "Win64 non-crossing accesses do not use whole shadow fallback");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 shadow localization preserves verifier");

  notdec::bin2llvm::runNativeLocalRegisterSSA(module);
  notdec::bin2llvm::runNativeRegisterInterfaceRewrite(module);
  llvm::Function *rewritten = module.getFunction("shadow_frame_test");
  check(rewritten != nullptr, "Win64 shadow test function survives pipeline");
  std::set<std::string> shadowAllocaNames;
  bool duplicateShadowAlloca = false;
  if (rewritten != nullptr) {
    for (llvm::Instruction &instruction : llvm::instructions(*rewritten)) {
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
      if (alloca == nullptr || !alloca->hasName() ||
          !alloca->getName().starts_with("notdec_stack.shadow")) {
        continue;
      }
      duplicateShadowAlloca |=
          !shadowAllocaNames.insert(alloca->getName().str()).second;
    }
  }
  check(rewritten != nullptr && !duplicateShadowAlloca,
        "Win64 late cleanup reuses existing shadow allocas");
  check(rewritten != nullptr && !hasRegisterRead(*rewritten, rbx),
        "Win64 RBX shadow save/restore leaves no RBX register read");
  check(rewritten != nullptr && !hasRegisterRead(*rewritten, rsp),
        "Win64 localized shadow accesses leave no RSP register read");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 shadow pipeline output verifies");
  return true;
}

bool testWin64VarArgShadowGuard(const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 va_start guard test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-va-start-shadow-guard", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createTestRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createTestRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createTestRegisterGlobal(module, "R8");
  llvm::GlobalVariable *r9 = createTestRegisterGlobal(module, "R9");
  llvm::Function *vfprintf = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {i64}, false),
      llvm::GlobalValue::ExternalLinkage, "__stdio_common_vfprintf", module);
  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "shadow_va_start_test", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspValue = builder.CreateLoad(i64, rsp, "rsp");
  struct ArgSave {
    llvm::GlobalVariable *Register;
    int64_t Offset;
  };
  for (const ArgSave &save : {ArgSave{rcx, 8}, ArgSave{rdx, 16},
                              ArgSave{r8, 24}, ArgSave{r9, 32}}) {
    llvm::Value *addr = builder.CreateAdd(
        rspValue, llvm::ConstantInt::get(i64, save.Offset),
        "va.save.addr");
    llvm::Value *ptr = builder.CreateIntToPtr(addr, ptrTy, "va.save.ptr");
    llvm::Value *value =
        builder.CreateLoad(i64, save.Register, "va.register");
    builder.CreateStore(value, ptr);
  }
  llvm::Value *argAddr = builder.CreateAdd(
      rspValue, llvm::ConstantInt::get(i64, 16), "va.arg.addr");
  builder.CreateCall(vfprintf, {argAddr});
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);
  check(!hasShadowAlloca(*function),
        "Win64 va_start guard skips shadow space localization");
  llvm::LoadInst *rspLoad = nullptr;
  int storeCount = 0;
  bool contiguousAdds = true;
  std::set<int64_t> offsets;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (load->getPointerOperand()->stripPointerCasts() == rsp) {
        rspLoad = load;
      }
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      llvm::Value *pointer = store->getPointerOperand();
      auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(pointer);
      if (intToPtr == nullptr) {
        continue;
      }
      auto *add = llvm::dyn_cast<llvm::BinaryOperator>(
          intToPtr->getOperand(0));
      if (add == nullptr || add->getOpcode() != llvm::Instruction::Add ||
          add->getOperand(0) != rspValue) {
        contiguousAdds = false;
        continue;
      }
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(add->getOperand(1));
      if (constant == nullptr) {
        contiguousAdds = false;
        continue;
      }
      offsets.insert(constant->getSExtValue());
      ++storeCount;
    }
  }
  check(rspLoad != nullptr,
        "Win64 va_start guard keeps original RSP-derived addresses");
  check(contiguousAdds && storeCount == 4 &&
            offsets == std::set<int64_t>({8, 16, 24, 32}),
        "Win64 va_start keeps contiguous [RSP+8..32] save slots");
  auto *argAdd = llvm::dyn_cast<llvm::BinaryOperator>(argAddr);
  check(argAdd != nullptr && argAdd->getOperand(0) == rspValue &&
            !argAdd->use_empty(),
        "Win64 va_start keeps [RSP+16] argument address unlocalized");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 va_start guard module verifies");
  return true;
}

llvm::Function *createTestWin64ChkstkHelper(
    llvm::Module &module, llvm::GlobalVariable *rsp,
    llvm::GlobalVariable *rax, llvm::GlobalVariable *r10,
    llvm::GlobalVariable *r11, llvm::GlobalVariable *gsOffset,
    llvm::GlobalVariable *cf, llvm::GlobalVariable *of,
    llvm::GlobalVariable *sf, llvm::GlobalVariable *zf,
    llvm::GlobalVariable *pf, llvm::GlobalVariable *rcx,
    bool writeRcx) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Function *helper = llvm::Function::Create(
      llvm::FunctionType::get(llvm::Type::getVoidTy(context), {}, false),
      llvm::GlobalValue::InternalLinkage, "__chkstk_helper", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", helper);
  llvm::BasicBlock *probeLoop =
      llvm::BasicBlock::Create(context, "probe.loop", helper);
  llvm::BasicBlock *exit =
      llvm::BasicBlock::Create(context, "exit", helper);

  llvm::IRBuilder<> builder(entry);
  llvm::Value *rspValue = builder.CreateLoad(i64, rsp, "rsp");
  llvm::Value *rspInner = builder.CreateAdd(
      rspValue, llvm::ConstantInt::get(i64, -16), "rsp.inner");
  builder.CreateStore(rspInner, rsp);
  builder.CreateStore(llvm::ConstantInt::get(i8, 0), cf);
  builder.CreateStore(llvm::ConstantInt::get(i8, 0), of);

  llvm::Value *r10Value = builder.CreateLoad(i64, r10, "r10");
  llvm::Value *r11Value = builder.CreateLoad(i64, r11, "r11");
  llvm::Value *slot0Ptr = builder.CreateIntToPtr(rspValue, ptrTy, "slot0.ptr");
  builder.CreateStore(r10Value, slot0Ptr);
  llvm::Value *slot1Addr = builder.CreateAdd(
      rspValue, llvm::ConstantInt::get(i64, 8), "slot1.addr");
  llvm::Value *slot1Ptr = builder.CreateIntToPtr(slot1Addr, ptrTy, "slot1.ptr");
  builder.CreateStore(r11Value, slot1Ptr);
  builder.CreateStore(llvm::ConstantInt::get(i64, 0), r11);
  builder.CreateStore(llvm::ConstantInt::get(i8, 0), sf);
  builder.CreateStore(llvm::ConstantInt::get(i8, 1), zf);
  builder.CreateStore(llvm::ConstantInt::get(i8, 1), pf);
  if (writeRcx) {
    builder.CreateStore(llvm::ConstantInt::get(i64, 0), rcx);
  }

  llvm::Value *raxValue = builder.CreateLoad(i64, rax, "rax");
  llvm::Value *gsValue = builder.CreateLoad(i64, gsOffset, "gs.offset");
  llvm::Value *stackLimitAddr = builder.CreateAdd(
      gsValue, llvm::ConstantInt::get(i64, 16), "stack.limit.addr");
  llvm::Value *stackLimitPtr =
      builder.CreateIntToPtr(stackLimitAddr, ptrTy, "stack.limit.ptr");
  llvm::Value *stackLimit =
      builder.CreateLoad(i64, stackLimitPtr, "stack.limit");
  llvm::Value *probeTarget =
      builder.CreateSub(stackLimit, raxValue, "probe.target");
  builder.CreateBr(probeLoop);

  builder.SetInsertPoint(probeLoop);
  llvm::Value *probeValue = builder.CreateLoad(i64, r11, "probe.value");
  llvm::Value *probeNext = builder.CreateAdd(
      probeValue, llvm::ConstantInt::get(i64, -4096), "probe.next");
  builder.CreateStore(probeNext, r11);
  llvm::Value *probePtr =
      builder.CreateIntToPtr(probeNext, ptrTy, "probe.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i8, 0), probePtr);
  llvm::Value *probeKeepGoing =
      builder.CreateICmpUGT(probeNext, probeTarget, "probe.cmp");
  builder.CreateCondBr(probeKeepGoing, probeLoop, exit);

  builder.SetInsertPoint(exit);
  llvm::Value *exitRsp = builder.CreateLoad(i64, rsp, "rsp.exit");
  llvm::Value *restoredRsp = builder.CreateAdd(
      exitRsp, llvm::ConstantInt::get(i64, 16), "rsp.restore");
  builder.CreateStore(restoredRsp, rsp);
  builder.CreateStore(llvm::ConstantInt::get(i8, 0), cf);
  builder.CreateStore(llvm::ConstantInt::get(i8, 0), of);
  builder.CreateStore(llvm::ConstantInt::get(i8, 0), sf);
  builder.CreateStore(llvm::ConstantInt::get(i8, 1), zf);
  builder.CreateStore(llvm::ConstantInt::get(i8, 1), pf);
  builder.CreateRetVoid();
  return helper;
}

llvm::AllocaInst *findUnderlyingTestAlloca(llvm::Value *value) {
  while (value != nullptr) {
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
      return alloca;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(value)) {
      value = gep->getPointerOperand();
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      value = cast->getOperand(0);
      continue;
    }
    break;
  }
  return nullptr;
}

bool hasLoadFromRegister(llvm::Function &function,
                         llvm::GlobalVariable *registerGlobal) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load != nullptr &&
        load->getPointerOperand()->stripPointerCasts() == registerGlobal) {
      return true;
    }
  }
  return false;
}

bool hasCallToFunction(llvm::Function &function,
                       llvm::Function *callee) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
    if (call != nullptr && call->getCalledFunction() == callee) {
      return true;
    }
  }
  return false;
}

bool testWin64ChkstkProbeFold(const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 chkstk test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-chkstk-probe", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createTestRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createTestRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createTestRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createTestRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *gsOffset =
      createTestRegisterGlobal(module, "GS_OFFSET");
  llvm::GlobalVariable *cf = createTestRegisterGlobal(module, "CF");
  llvm::GlobalVariable *of = createTestRegisterGlobal(module, "OF");
  llvm::GlobalVariable *sf = createTestRegisterGlobal(module, "SF");
  llvm::GlobalVariable *zf = createTestRegisterGlobal(module, "ZF");
  llvm::GlobalVariable *pf = createTestRegisterGlobal(module, "PF");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i64, 0), "chkstk.sink");
  llvm::Function *helper = createTestWin64ChkstkHelper(
      module, rsp, rax, r10, r11, gsOffset, cf, of, sf, zf, pf, rcx,
      /*writeRcx=*/false);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "large_frame_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(llvm::ConstantInt::get(i64, 16528), rax);
  llvm::CallInst *helperCall = builder.CreateCall(helper);
  llvm::Value *rspValue = builder.CreateLoad(i64, rsp, "rsp");
  llvm::Value *raxValue = builder.CreateLoad(i64, rax, "rax");
  llvm::Value *newRsp =
      builder.CreateSub(rspValue, raxValue, "rsp.alloc");
  builder.CreateStore(newRsp, rsp);
  llvm::Value *rspAfter = builder.CreateLoad(i64, rsp, "rsp.after");
  llvm::Value *payloadAddr = builder.CreateAdd(
      rspAfter, llvm::ConstantInt::get(i64, 16512), "payload.addr");
  llvm::Value *payloadPtr =
      builder.CreateIntToPtr(payloadAddr, ptrTy, "payload.ptr");
  llvm::StoreInst *payloadStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 123456), payloadPtr);
  llvm::LoadInst *payloadLoad = builder.CreateLoad(i64, payloadPtr, "payload");
  builder.CreateStore(payloadLoad, sink);
  builder.CreateRetVoid();

  llvm::Function *partialWrite = getOrInsertNativeRegisterPartialWrite(
      module, ptrTy, i32, 64, 32);
  llvm::Function *function32 = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "large_frame_fn_32bit", module);
  llvm::BasicBlock *entry32 =
      llvm::BasicBlock::Create(context, "entry", function32);
  llvm::IRBuilder<> builder32(entry32);
  builder32.CreateCall(partialWrite,
                       {rax, llvm::ConstantInt::get(i32, 16384),
                        llvm::ConstantInt::get(i64, 0)});
  builder32.CreateCall(partialWrite,
                       {rax, llvm::ConstantInt::get(i32, 0),
                        llvm::ConstantInt::get(i64, 32)});
  builder32.CreateCall(helper);
  llvm::Value *rspValue32 = builder32.CreateLoad(i64, rsp, "rsp");
  llvm::Value *raxValue32 = builder32.CreateLoad(i64, rax, "rax");
  llvm::Value *newRsp32 =
      builder32.CreateSub(rspValue32, raxValue32, "rsp.alloc");
  builder32.CreateStore(newRsp32, rsp);
  llvm::Value *rspAfter32 =
      builder32.CreateLoad(i64, rsp, "rsp.after");
  llvm::Value *payloadAddr32 = builder32.CreateAdd(
      rspAfter32, llvm::ConstantInt::get(i64, 16368), "payload.addr");
  llvm::Value *payloadPtr32 =
      builder32.CreateIntToPtr(payloadAddr32, ptrTy, "payload.ptr");
  llvm::LoadInst *payload32 =
      builder32.CreateLoad(i64, payloadPtr32, "payload");
  builder32.CreateStore(payload32, sink);
  builder32.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);

  check(module.getFunction("__chkstk_helper") == nullptr,
        "Win64 chkstk folds calls and removes dead internal helper");
  check(helperCall->getParent() == nullptr,
        "Win64 chkstk call @__chkstk_helper is erased");
  check(!hasLoadFromRegister(*function, rax),
        "Win64 chkstk replaces post-call RAX load with constant");
  check(!hasLoadFromRegister(*function32, rax),
        "Win64 chkstk replaces 32-bit partial_write RAX load");
  llvm::AllocaInst *nativeFrame =
      findAllocaByName(*function, "notdec_stack.native");
  llvm::AllocaInst *nativeFrame32 =
      findAllocaByName(*function32, "notdec_stack.native");
  check(nativeFrame != nullptr,
        "Win64 chkstk folding creates notdec_stack.native frame");
  check(nativeFrame32 != nullptr,
        "Win64 chkstk 32-bit fold creates notdec_stack.native frame");
  llvm::AllocaInst *payloadAlloca = findUnderlyingTestAlloca(
      payloadStore->getParent() != nullptr
          ? payloadStore->getPointerOperand()
          : nullptr);
  check(payloadStore->getParent() != nullptr && payloadAlloca != nullptr &&
            payloadAlloca->hasName() &&
            payloadAlloca->getName().starts_with("notdec_stack.native"),
        "Win64 chkstk [rsp+16512] access lands in native frame alloca");
  llvm::AllocaInst *payloadAlloca32 = findUnderlyingTestAlloca(
      payload32->getParent() != nullptr ? payload32->getPointerOperand()
                                        : nullptr);
  check(payload32->getParent() != nullptr && payloadAlloca32 != nullptr &&
            payloadAlloca32->hasName() &&
            payloadAlloca32->getName().starts_with("notdec_stack.native"),
        "Win64 chkstk 32-bit [rsp+16368] access lands in native frame alloca");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 chkstk folded module verifies");
  return true;
}

bool testWin64ChkstkConstantSubFold(const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 chkstk constant-sub test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-chkstk-constant-sub", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createTestRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createTestRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createTestRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createTestRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *gsOffset =
      createTestRegisterGlobal(module, "GS_OFFSET");
  llvm::GlobalVariable *cf = createTestRegisterGlobal(module, "CF");
  llvm::GlobalVariable *of = createTestRegisterGlobal(module, "OF");
  llvm::GlobalVariable *sf = createTestRegisterGlobal(module, "SF");
  llvm::GlobalVariable *zf = createTestRegisterGlobal(module, "ZF");
  llvm::GlobalVariable *pf = createTestRegisterGlobal(module, "PF");
  llvm::Function *helper = createTestWin64ChkstkHelper(
      module, rsp, rax, r10, r11, gsOffset, cf, of, sf, zf, pf, rcx,
      /*writeRcx=*/false);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "constant_sub_frame_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(llvm::ConstantInt::get(i64, 16528), rax);
  builder.CreateCall(helper);
  llvm::LoadInst *raxLoad = builder.CreateLoad(i64, rax, "rax");
  builder.CreateSub(llvm::ConstantInt::get(i64, 0), raxLoad, "frame.zero.sub");
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);

  check(module.getFunction("__chkstk_helper") == nullptr,
        "Win64 chkstk constant-sub fold removes dead helper");
  bool hasSub = false;
  for (llvm::Instruction &instruction : llvm::instructions(*function)) {
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&instruction)) {
      hasSub |= binary->getOpcode() == llvm::Instruction::Sub;
    }
  }
  check(!hasSub, "Win64 chkstk constant-sub fold erases folded sub");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 chkstk constant-sub folded module verifies");
  return true;
}

bool testWin64ChkstkOneHopThunkFold(const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 chkstk thunk test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-chkstk-thunk", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createTestRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createTestRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createTestRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createTestRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *gsOffset =
      createTestRegisterGlobal(module, "GS_OFFSET");
  llvm::GlobalVariable *cf = createTestRegisterGlobal(module, "CF");
  llvm::GlobalVariable *of = createTestRegisterGlobal(module, "OF");
  llvm::GlobalVariable *sf = createTestRegisterGlobal(module, "SF");
  llvm::GlobalVariable *zf = createTestRegisterGlobal(module, "ZF");
  llvm::GlobalVariable *pf = createTestRegisterGlobal(module, "PF");
  auto *sink = new llvm::GlobalVariable(
      module, i64, false, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantInt::get(i64, 0), "chkstk.thunk.sink");
  llvm::Function *helper = createTestWin64ChkstkHelper(
      module, rsp, rax, r10, r11, gsOffset, cf, of, sf, zf, pf, rcx,
      /*writeRcx=*/false);
  llvm::Function *thunk = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "__chkstk_thunk", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", thunk);
    llvm::IRBuilder<> builder(entry);
    builder.CreateCall(helper);
    builder.CreateRetVoid();
  }

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "thunked_large_frame_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(llvm::ConstantInt::get(i64, 16528), rax);
  builder.CreateCall(thunk);
  llvm::Value *rspValue = builder.CreateLoad(i64, rsp, "rsp");
  llvm::Value *raxValue = builder.CreateLoad(i64, rax, "rax");
  llvm::Value *newRsp =
      builder.CreateSub(rspValue, raxValue, "rsp.alloc");
  builder.CreateStore(newRsp, rsp);
  llvm::Value *rspAfter = builder.CreateLoad(i64, rsp, "rsp.after");
  llvm::Value *payloadAddr = builder.CreateAdd(
      rspAfter, llvm::ConstantInt::get(i64, 16512), "payload.addr");
  llvm::Value *payloadPtr =
      builder.CreateIntToPtr(payloadAddr, ptrTy, "payload.ptr");
  llvm::StoreInst *payloadStore = builder.CreateStore(
      llvm::ConstantInt::get(i64, 654321), payloadPtr);
  llvm::LoadInst *payloadLoad =
      builder.CreateLoad(i64, payloadPtr, "payload");
  builder.CreateStore(payloadLoad, sink);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);

  check(module.getFunction("__chkstk_thunk") == nullptr,
        "Win64 chkstk folds calls through one-hop internal thunk and "
        "removes dead thunk");
  check(module.getFunction("__chkstk_helper") == nullptr,
        "Win64 chkstk removes dead helper after thunk removal");
  check(!hasLoadFromRegister(*function, rax),
        "Win64 chkstk thunk fold replaces post-call RAX load with constant");
  check(findAllocaByName(*function, "notdec_stack.native") != nullptr,
        "Win64 chkstk thunk fold creates notdec_stack.native frame");
  llvm::AllocaInst *payloadAlloca = findUnderlyingTestAlloca(
      payloadStore->getParent() != nullptr
          ? payloadStore->getPointerOperand()
          : nullptr);
  check(payloadStore->getParent() != nullptr && payloadAlloca != nullptr &&
            payloadAlloca->hasName() &&
            payloadAlloca->getName().starts_with("notdec_stack.native"),
        "Win64 chkstk thunk [rsp+16512] access lands in native frame alloca");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 chkstk thunk folded module verifies");
  return true;
}

bool testWin64ChkstkProbeGuard(const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 chkstk guard test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-chkstk-guard", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rsp = createTestRegisterGlobal(module, "RSP");
  llvm::GlobalVariable *rax = createTestRegisterGlobal(module, "RAX");
  llvm::GlobalVariable *r10 = createTestRegisterGlobal(module, "R10");
  llvm::GlobalVariable *r11 = createTestRegisterGlobal(module, "R11");
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *gsOffset =
      createTestRegisterGlobal(module, "GS_OFFSET");
  llvm::GlobalVariable *cf = createTestRegisterGlobal(module, "CF");
  llvm::GlobalVariable *of = createTestRegisterGlobal(module, "OF");
  llvm::GlobalVariable *sf = createTestRegisterGlobal(module, "SF");
  llvm::GlobalVariable *zf = createTestRegisterGlobal(module, "ZF");
  llvm::GlobalVariable *pf = createTestRegisterGlobal(module, "PF");
  llvm::Function *helper = createTestWin64ChkstkHelper(
      module, rsp, rax, r10, r11, gsOffset, cf, of, sf, zf, pf, rcx,
      /*writeRcx=*/true);

  llvm::Function *function = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "large_frame_guard_fn", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", function);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(llvm::ConstantInt::get(i64, 16528), rax);
  builder.CreateCall(helper);
  llvm::Value *rspValue = builder.CreateLoad(i64, rsp, "rsp");
  llvm::LoadInst *raxLoad = builder.CreateLoad(i64, rax, "rax");
  llvm::BinaryOperator *frameSub = llvm::cast<llvm::BinaryOperator>(
      builder.CreateSub(rspValue, raxLoad, "rsp.alloc"));
  builder.CreateStore(frameSub, rsp);
  llvm::Value *rspAfter = builder.CreateLoad(i64, rsp, "rsp.after");
  llvm::Value *payloadAddr = builder.CreateAdd(
      rspAfter, llvm::ConstantInt::get(i64, 16512), "payload.addr");
  llvm::Value *payloadPtr =
      builder.CreateIntToPtr(payloadAddr, ptrTy, "payload.ptr");
  builder.CreateStore(llvm::ConstantInt::get(i64, 123456), payloadPtr);
  builder.CreateRetVoid();

  notdec::bin2llvm::runNativeStackFrameRewrite(module);

  check(module.getFunction("__chkstk_helper") == helper,
        "Win64 chkstk guard keeps helper that writes RCX");
  check(hasCallToFunction(*function, helper),
        "Win64 chkstk guard keeps call when helper writes RCX");
  check(raxLoad->getParent() != nullptr &&
            hasLoadFromRegister(*function, rax),
        "Win64 chkstk guard preserves post-call RAX load");
  check(frameSub->getParent() != nullptr &&
            frameSub->getOpcode() == llvm::Instruction::Sub,
        "Win64 chkstk guard does not fold sub rsp, rax");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 chkstk guard module verifies");
  return true;
}

bool testWin64MsvcGsCookieCleanupRemovesCheckAndHelpers(
    const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 GS cookie test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-gs-cookie-cleanup", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i16 = llvm::Type::getInt16Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  constexpr uint64_t kCookieAddress = 0x140004000ull;
  llvm::Value *cookiePtr = llvm::ConstantExpr::getIntToPtr(
      llvm::ConstantInt::get(i64, kCookieAddress), ptrTy);

  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *cf = createTestRegisterGlobal(module, "CF");
  llvm::Function *processorFeature = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::ExternalLinkage, "IsProcessorFeaturePresent",
      module);
  llvm::Function *userop = llvm::Function::Create(
      llvm::FunctionType::get(i64, {i8}, false),
      llvm::GlobalValue::ExternalLinkage,
      "notdec.register.userop.swi.i64.i8", module);

  llvm::Function *reportFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "report_gsfailure", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", reportFn);
    llvm::IRBuilder<> builder(entry);
    builder.CreateStore(llvm::ConstantInt::get(i64, 23), rcx);
    builder.CreateCall(processorFeature);
    builder.CreateCall(userop, {llvm::ConstantInt::get(i8, 41)});
    builder.CreateRetVoid();
  }

  llvm::Function *checkFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "security_check_cookie", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", checkFn);
    llvm::BasicBlock *high =
        llvm::BasicBlock::Create(context, "high", checkFn);
    llvm::BasicBlock *fail =
        llvm::BasicBlock::Create(context, "fail", checkFn);
    llvm::BasicBlock *done =
        llvm::BasicBlock::Create(context, "done", checkFn);
    llvm::IRBuilder<> builder(entry);
    llvm::LoadInst *cookieLoad =
        builder.CreateLoad(i64, cookiePtr, "cookie");
    llvm::LoadInst *rcxLoad = builder.CreateLoad(i64, rcx, "rcx");
    llvm::Value *equal =
        builder.CreateICmpEQ(cookieLoad, rcxLoad, "cookie.eq");
    builder.CreateStore(llvm::ConstantInt::get(i64, 0), rcx);
    builder.CreateStore(llvm::ConstantInt::get(i8, 0), cf);
    builder.CreateCondBr(equal, high, fail);

    builder.SetInsertPoint(high);
    llvm::Value *rcxAgain = builder.CreateLoad(i64, rcx, "rcx.again");
    llvm::Function *fshl = llvm::Intrinsic::getOrInsertDeclaration(
        &module, llvm::Intrinsic::fshl, llvm::ArrayRef<llvm::Type *>{i64});
    llvm::Value *rotated = builder.CreateCall(
        fshl, {rcxAgain, rcxAgain, llvm::ConstantInt::get(i64, 16)}, "rot");
    llvm::Value *upper =
        builder.CreateTrunc(rotated, i16, "cookie.upper");
    llvm::Value *upperZero =
        builder.CreateICmpEQ(upper, llvm::ConstantInt::get(i16, 0),
                             "cookie.upper.zero");
    builder.CreateCondBr(upperZero, done, fail);

    builder.SetInsertPoint(fail);
    builder.CreateCall(reportFn);
    builder.CreateBr(done);

    builder.SetInsertPoint(done);
    builder.CreateRetVoid();
  }

  llvm::Function *protectedFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "protected_fn", module);
  {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(context, "entry", protectedFn);
    llvm::IRBuilder<> builder(entry);
    llvm::AllocaInst *slot =
        builder.CreateAlloca(i64, nullptr, "cookie.slot");
    llvm::Value *salt = llvm::ConstantInt::get(i64, 0x1234);
    llvm::LoadInst *cookieLoad =
        builder.CreateLoad(i64, cookiePtr, "cookie.prologue");
    llvm::Value *encoded =
        builder.CreateXor(cookieLoad, salt, "cookie.encoded");
    builder.CreateStore(encoded, slot);
    llvm::LoadInst *loaded =
        builder.CreateLoad(i64, slot, "cookie.saved");
    llvm::Value *decoded =
        builder.CreateXor(loaded, salt, "cookie.decoded");
    builder.CreateStore(decoded, rcx);
    builder.CreateCall(checkFn);
    builder.CreateRetVoid();
  }

  NativeStackCanaryCleanupSummary summary =
      runNativeStackCanaryCleanup(module);
  check(module.getFunction("report_gsfailure") == nullptr,
        "Win64 GS cookie cleanup removes dead report_gsfailure helper");
  check(module.getFunction("security_check_cookie") == nullptr,
        "Win64 GS cookie cleanup removes dead security_check_cookie helper");
  check(module.getFunction("protected_fn") == protectedFn,
        "Win64 GS cookie cleanup keeps protected_fn");
  int callCount = 0;
  int xorCount = 0;
  int storeCount = 0;
  for (llvm::Instruction &instruction : llvm::instructions(*protectedFn)) {
    if (llvm::isa<llvm::CallBase>(&instruction)) {
      ++callCount;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&instruction)) {
      if (binary->getOpcode() == llvm::Instruction::Xor) {
        ++xorCount;
      }
    }
    if (llvm::isa<llvm::StoreInst>(&instruction)) {
      ++storeCount;
    }
  }
  check(callCount == 0, "Win64 GS cookie cleanup removes check call");
  check(xorCount == 0 && storeCount == 0,
        "Win64 GS cookie cleanup removes prologue/epilogue cookie XOR and stores");
  check(summary.CanaryChecksRemoved == 1 &&
            summary.FailFunctionsRemoved == 2,
        "Win64 GS cookie cleanup summary counts removed check and helpers");
  check(!llvm::verifyModule(module, &llvm::errs()),
        "Win64 GS cookie cleanup module verifies");
  return true;
}

bool testWin64MsvcGsCookieCleanupSkipsNonMatchingHelper(
    const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 GS cookie negative test parses Win64 ABI")) {
    return false;
  }

  auto runNegativeCase = [&](bool writeExternalMemory, bool callReport,
                             const std::string &label) -> bool {
    llvm::LLVMContext context;
    llvm::Module module("win64-gs-cookie-negative", context);
    module.setDataLayout("e-p:64:64");
    attachNativeAbiMetadata(module, *abi);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::Type *i16 = llvm::Type::getInt16Ty(context);
    llvm::Type *i8 = llvm::Type::getInt8Ty(context);
    llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(context);
    constexpr uint64_t kCookieAddress = 0x140004000ull;
    llvm::Value *cookiePtr = llvm::ConstantExpr::getIntToPtr(
        llvm::ConstantInt::get(i64, kCookieAddress), ptrTy);

    llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
    auto *externalSink = new llvm::GlobalVariable(
        module, i64, false, llvm::GlobalValue::ExternalLinkage, nullptr,
        "external_sink");
    llvm::Function *processorFeature = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::ExternalLinkage, "IsProcessorFeaturePresent",
        module);
    llvm::Function *userop = llvm::Function::Create(
        llvm::FunctionType::get(i64, {i8}, false),
        llvm::GlobalValue::ExternalLinkage,
        "notdec.register.userop.swi.i64.i8", module);
    llvm::Function *reportFn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, "report_gsfailure", module);
    {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", reportFn);
      llvm::IRBuilder<> builder(entry);
      builder.CreateStore(llvm::ConstantInt::get(i64, 23), rcx);
      builder.CreateCall(processorFeature);
      builder.CreateCall(userop, {llvm::ConstantInt::get(i8, 41)});
      builder.CreateRetVoid();
    }

    llvm::Function *checkFn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, "security_check_cookie", module);
    {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", checkFn);
      llvm::BasicBlock *high =
          llvm::BasicBlock::Create(context, "high", checkFn);
      llvm::BasicBlock *fail =
          llvm::BasicBlock::Create(context, "fail", checkFn);
      llvm::BasicBlock *done =
          llvm::BasicBlock::Create(context, "done", checkFn);
      llvm::IRBuilder<> builder(entry);
      llvm::LoadInst *cookieLoad =
          builder.CreateLoad(i64, cookiePtr, "cookie");
      llvm::LoadInst *rcxLoad = builder.CreateLoad(i64, rcx, "rcx");
      llvm::Value *equal =
          builder.CreateICmpEQ(cookieLoad, rcxLoad, "cookie.eq");
      builder.CreateCondBr(equal, high, fail);

      builder.SetInsertPoint(high);
      llvm::Value *rcxAgain = builder.CreateLoad(i64, rcx, "rcx.again");
      llvm::Function *fshl = llvm::Intrinsic::getOrInsertDeclaration(
          &module, llvm::Intrinsic::fshl,
          llvm::ArrayRef<llvm::Type *>{i64});
      llvm::Value *rotated = builder.CreateCall(
          fshl, {rcxAgain, rcxAgain, llvm::ConstantInt::get(i64, 16)},
          "rot");
      llvm::Value *upper = builder.CreateTrunc(rotated, i16, "cookie.upper");
      llvm::Value *upperZero =
          builder.CreateICmpEQ(upper, llvm::ConstantInt::get(i16, 0),
                               "cookie.upper.zero");
      builder.CreateCondBr(upperZero, done, fail);

      builder.SetInsertPoint(fail);
      if (writeExternalMemory) {
        builder.CreateStore(llvm::ConstantInt::get(i64, 0), externalSink);
      }
      if (callReport) {
        builder.CreateCall(reportFn);
      }
      builder.CreateBr(done);

      builder.SetInsertPoint(done);
      builder.CreateRetVoid();
    }

    llvm::Function *protectedFn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, "protected_fn", module);
    {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", protectedFn);
      llvm::IRBuilder<> builder(entry);
      llvm::AllocaInst *slot =
          builder.CreateAlloca(i64, nullptr, "cookie.slot");
      llvm::Value *salt = llvm::ConstantInt::get(i64, 0x1234);
      llvm::LoadInst *cookieLoad =
          builder.CreateLoad(i64, cookiePtr, "cookie.prologue");
      llvm::Value *encoded =
          builder.CreateXor(cookieLoad, salt, "cookie.encoded");
      builder.CreateStore(encoded, slot);
      llvm::LoadInst *loaded =
          builder.CreateLoad(i64, slot, "cookie.saved");
      llvm::Value *decoded =
          builder.CreateXor(loaded, salt, "cookie.decoded");
      builder.CreateStore(decoded, rcx);
      builder.CreateCall(checkFn);
      builder.CreateRetVoid();
    }

    NativeStackCanaryCleanupSummary summary =
        runNativeStackCanaryCleanup(module);
    bool ok = true;
    ok &= check(module.getFunction("security_check_cookie") == checkFn,
                label + " keeps non-matching check helper");
    ok &= check(module.getFunction("report_gsfailure") == reportFn,
                label + " keeps report_gsfailure helper");
    ok &= check(hasCallToFunction(*protectedFn, checkFn),
                label + " keeps check call in protected_fn");
    ok &= check(summary.CanaryChecksRemoved == 0 &&
                    summary.FailFunctionsRemoved == 0,
                label + " reports no cleanup");
    ok &= check(!llvm::verifyModule(module, &llvm::errs()),
                label + " module verifies");
    return ok;
  };

  bool ok = true;
  ok &= runNegativeCase(/*writeExternalMemory=*/true, /*callReport=*/true,
                        "Win64 GS cookie external-memory write");
  ok &= runNegativeCase(/*writeExternalMemory=*/false, /*callReport=*/false,
                        "Win64 GS cookie missing report_gsfailure call");
  return ok;
}

bool testWin64MsvcGsCookieCleanupGuardsSaltAndRcxLiveness(
    const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 GS cookie guard test parses Win64 ABI")) {
    return false;
  }

  enum class GuardKind {
    VolatileSaltAcrossCall,
    RspModifiedAfterSlotLoad,
    RcxLiveAfterCheckCall,
  };
  auto runCase = [&](GuardKind kind, const std::string &label) -> bool {
    llvm::LLVMContext context;
    llvm::Module module("win64-gs-cookie-guard", context);
    module.setDataLayout("e-p:64:64");
    attachNativeAbiMetadata(module, *abi);
    llvm::Type *i64 = llvm::Type::getInt64Ty(context);
    llvm::Type *i16 = llvm::Type::getInt16Ty(context);
    llvm::Type *i8 = llvm::Type::getInt8Ty(context);
    llvm::Type *ptrTy = llvm::PointerType::get(context, 0);
    llvm::Type *voidTy = llvm::Type::getVoidTy(context);
    constexpr uint64_t kCookieAddress = 0x140004000ull;
    llvm::Value *cookiePtr = llvm::ConstantExpr::getIntToPtr(
        llvm::ConstantInt::get(i64, kCookieAddress), ptrTy);

    llvm::GlobalVariable *rsp = createTestRegisterGlobal(module, "RSP");
    llvm::GlobalVariable *rax = createTestRegisterGlobal(module, "RAX");
    llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
    llvm::GlobalVariable *cf = createTestRegisterGlobal(module, "CF");
    llvm::Function *processorFeature = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::ExternalLinkage, "IsProcessorFeaturePresent",
        module);
    llvm::Function *userop = llvm::Function::Create(
        llvm::FunctionType::get(i64, {i8}, false),
        llvm::GlobalValue::ExternalLinkage,
        "notdec.register.userop.swi.i64.i8", module);
    llvm::Function *reportFn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, "report_gsfailure", module);
    {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", reportFn);
      llvm::IRBuilder<> builder(entry);
      builder.CreateStore(llvm::ConstantInt::get(i64, 23), rcx);
      builder.CreateCall(processorFeature);
      builder.CreateCall(userop, {llvm::ConstantInt::get(i8, 41)});
      builder.CreateRetVoid();
    }

    llvm::Function *checkFn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, "security_check_cookie", module);
    {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", checkFn);
      llvm::BasicBlock *high =
          llvm::BasicBlock::Create(context, "high", checkFn);
      llvm::BasicBlock *fail =
          llvm::BasicBlock::Create(context, "fail", checkFn);
      llvm::BasicBlock *done =
          llvm::BasicBlock::Create(context, "done", checkFn);
      llvm::IRBuilder<> builder(entry);
      llvm::LoadInst *cookieLoad = builder.CreateLoad(i64, cookiePtr, "cookie");
      llvm::LoadInst *rcxLoad = builder.CreateLoad(i64, rcx, "rcx");
      llvm::Value *equal =
          builder.CreateICmpEQ(cookieLoad, rcxLoad, "cookie.eq");
      builder.CreateStore(llvm::ConstantInt::get(i64, 0), rcx);
      builder.CreateStore(llvm::ConstantInt::get(i8, 0), cf);
      builder.CreateCondBr(equal, high, fail);

      builder.SetInsertPoint(high);
      llvm::Value *rcxAgain = builder.CreateLoad(i64, rcx, "rcx.again");
      llvm::Function *fshl = llvm::Intrinsic::getOrInsertDeclaration(
          &module, llvm::Intrinsic::fshl, llvm::ArrayRef<llvm::Type *>{i64});
      llvm::Value *rotated = builder.CreateCall(
          fshl, {rcxAgain, rcxAgain, llvm::ConstantInt::get(i64, 16)}, "rot");
      llvm::Value *upper = builder.CreateTrunc(rotated, i16, "cookie.upper");
      llvm::Value *upperZero =
          builder.CreateICmpEQ(upper, llvm::ConstantInt::get(i16, 0),
                               "cookie.upper.zero");
      builder.CreateCondBr(upperZero, done, fail);

      builder.SetInsertPoint(fail);
      builder.CreateCall(reportFn);
      builder.CreateBr(done);

      builder.SetInsertPoint(done);
      builder.CreateRetVoid();
    }

    llvm::Function *protectedFn = llvm::Function::Create(
        llvm::FunctionType::get(voidTy, {}, false),
        llvm::GlobalValue::InternalLinkage, "protected_fn", module);
    {
      llvm::BasicBlock *entry =
          llvm::BasicBlock::Create(context, "entry", protectedFn);
      llvm::IRBuilder<> builder(entry);
      llvm::AllocaInst *slot =
          builder.CreateAlloca(i64, nullptr, "cookie.slot");
      llvm::Value *cookieLoad =
          builder.CreateLoad(i64, cookiePtr, "cookie.prologue");
      llvm::Value *slotSalt = nullptr;
      llvm::Value *epilogueSalt = nullptr;
      llvm::LoadInst *loaded = nullptr;
      if (kind == GuardKind::VolatileSaltAcrossCall) {
        llvm::Function *foo = llvm::Function::Create(
            llvm::FunctionType::get(voidTy, {}, false),
            llvm::GlobalValue::ExternalLinkage, "foo", module);
        slotSalt = builder.CreateLoad(i64, rax, "salt.prologue");
        llvm::Value *encoded =
            builder.CreateXor(cookieLoad, slotSalt, "cookie.encoded");
        builder.CreateStore(encoded, slot);
        builder.CreateCall(foo);
        loaded = builder.CreateLoad(i64, slot, "cookie.saved");
        epilogueSalt = builder.CreateLoad(i64, rax, "salt.epilogue");
      } else if (kind == GuardKind::RspModifiedAfterSlotLoad) {
        slotSalt = builder.CreateLoad(i64, rsp, "salt.prologue");
        llvm::Value *encoded =
            builder.CreateXor(cookieLoad, slotSalt, "cookie.encoded");
        builder.CreateStore(encoded, slot);
        loaded = builder.CreateLoad(i64, slot, "cookie.saved");
        llvm::Value *bumpedRsp = builder.CreateAdd(
            slotSalt, llvm::ConstantInt::get(i64, 64), "rsp.bump");
        builder.CreateStore(bumpedRsp, rsp);
        epilogueSalt = builder.CreateLoad(i64, rsp, "salt.epilogue");
      } else {
        slotSalt = llvm::ConstantInt::get(i64, 0x1234);
        llvm::Value *encoded =
            builder.CreateXor(cookieLoad, slotSalt, "cookie.encoded");
        builder.CreateStore(encoded, slot);
        loaded = builder.CreateLoad(i64, slot, "cookie.saved");
        epilogueSalt = slotSalt;
      }
      llvm::Value *decoded =
          builder.CreateXor(loaded, epilogueSalt, "cookie.decoded");
      builder.CreateStore(decoded, rcx);
      builder.CreateCall(checkFn);
      if (kind == GuardKind::RcxLiveAfterCheckCall) {
        llvm::LoadInst *rcxAfter =
            builder.CreateLoad(i64, rcx, "rcx.after");
        auto *sink = new llvm::GlobalVariable(
            module, i64, false, llvm::GlobalValue::InternalLinkage,
            llvm::ConstantInt::get(i64, 0), "rcx.sink");
        builder.CreateStore(rcxAfter, sink);
      }
      builder.CreateRetVoid();
    }

    NativeStackCanaryCleanupSummary summary =
        runNativeStackCanaryCleanup(module);
    bool ok = true;
    ok &= check(module.getFunction("security_check_cookie") == checkFn,
                label + " keeps check helper");
    ok &= check(module.getFunction("report_gsfailure") == reportFn,
                label + " keeps report_gsfailure helper");
    ok &= check(hasCallToFunction(*protectedFn, checkFn),
                label + " keeps security_check_cookie call");
    ok &= check(summary.CanaryChecksRemoved == 0 &&
                    summary.FailFunctionsRemoved == 0,
                label + " reports no cleanup");
    ok &= check(!llvm::verifyModule(module, &llvm::errs()),
                label + " module verifies");
    return ok;
  };

  bool ok = true;
  ok &= runCase(GuardKind::VolatileSaltAcrossCall,
                "Win64 GS cookie volatile salt across call");
  ok &= runCase(GuardKind::RspModifiedAfterSlotLoad,
                "Win64 GS cookie RSP modified before epilogue salt load");
  ok &= runCase(GuardKind::RcxLiveAfterCheckCall,
                "Win64 GS cookie RCX live after check call");
  return ok;
}

bool testWin64MemsetSecondArgumentIsI8(const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 memset i8 test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-memset-i8", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *i8 = llvm::Type::getInt8Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createTestRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createTestRegisterGlobal(module, "R8");
  llvm::Function *atoiFn = llvm::Function::Create(
      llvm::FunctionType::get(i32, {}, false),
      llvm::GlobalValue::ExternalLinkage, "atoi", module);
  llvm::Function *memsetFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::ExternalLinkage, "memset", module);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "memset_i8_caller", module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateCall(atoiFn);
  builder.CreateStore(llvm::ConstantInt::get(i64, 0x1000), rcx);
  llvm::Function *partialWrite8 =
      getOrInsertNativeRegisterPartialWrite(module, rdx->getType(), i8, 64, 8);
  builder.CreateCall(partialWrite8,
                     {rdx, llvm::ConstantInt::get(i8, 1),
                      llvm::ConstantInt::get(i64, 0)});
  builder.CreateStore(llvm::ConstantInt::get(i64, 16), r8);
  builder.CreateCall(memsetFn);
  builder.CreateRetVoid();

  runNativeLocalRegisterSSA(module);
  runNativeRegisterInterfaceRewrite(module);

  memsetFn = module.getFunction("memset");
  caller = module.getFunction("memset_i8_caller");
  atoiFn = module.getFunction("atoi");
  bool ok = check(memsetFn != nullptr && caller != nullptr,
                  "Win64 memset i8 test keeps memset and caller");
  ok &= check(atoiFn != nullptr,
              "Win64 memset i8 test keeps atoi clobber call");
  ok &= check(memsetFn != nullptr &&
                  memsetFn->getFunctionType()->getNumParams() == 3 &&
                  memsetFn->getFunctionType()->getParamType(0)->isIntegerTy(64) &&
                  memsetFn->getFunctionType()->getParamType(1)->isIntegerTy(8) &&
                  memsetFn->getFunctionType()->getParamType(2)->isIntegerTy(64),
              "memset declaration is typed as (i64, i8, i64)");
  const llvm::CallBase *memsetCall = nullptr;
  if (caller != nullptr) {
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (call->getCalledFunction() == memsetFn) {
          memsetCall = call;
        }
      }
    }
  }
  ok &= check(memsetCall != nullptr && memsetCall->arg_size() == 3 &&
                  memsetCall->getFunctionType()->getParamType(1)->isIntegerTy(8),
              "memset callsite signature has i8 second parameter");
  ok &= check(caller != nullptr && !hasRegisterRead(*caller, rdx),
              "memset callsite leaves no RDX register read");
  ok &= check(caller != nullptr &&
                  !llvm::verifyFunction(*caller, &llvm::errs()),
              "memset i8 rewritten function verifies");
  return ok;
}

bool testWin64MemsetI8WithWide32BitZeroWrite(
    const std::string &winCspecPath) {
  std::string error;
  std::optional<NativeAbiSpec> abi =
      parseGhidraCspecDefaultAbi(winCspecPath, error);
  if (!check(abi.has_value() && isX86_64Win64Abi(*abi),
             "Win64 wide memset i8 test parses Win64 ABI")) {
    return false;
  }
  llvm::LLVMContext context;
  llvm::Module module("win64-memset-i8-wide-zero", context);
  module.setDataLayout("e-p:64:64");
  attachNativeAbiMetadata(module, *abi);
  llvm::Type *i64 = llvm::Type::getInt64Ty(context);
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Type *voidTy = llvm::Type::getVoidTy(context);
  llvm::GlobalVariable *rcx = createTestRegisterGlobal(module, "RCX");
  llvm::GlobalVariable *rdx = createTestRegisterGlobal(module, "RDX");
  llvm::GlobalVariable *r8 = createTestRegisterGlobal(module, "R8");
  llvm::Function *memsetFn = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::ExternalLinkage, "memset", module);
  llvm::Function *caller = llvm::Function::Create(
      llvm::FunctionType::get(voidTy, {}, false),
      llvm::GlobalValue::InternalLinkage, "memset_i8_wide_zero_caller",
      module);
  llvm::BasicBlock *entry =
      llvm::BasicBlock::Create(context, "entry", caller);
  llvm::IRBuilder<> builder(entry);
  builder.CreateStore(llvm::ConstantInt::get(i64, 0x1000), rcx);
  // 32 位写零（模拟 xor edx, edx）：不产生 bit 8 边界，PlannedRanges[RDX]
  // 只剩宽粒度分段，覆盖 [0:8) 的 i8 外部参数槽无法精确拼接。
  llvm::Function *partialWrite32 =
      getOrInsertNativeRegisterPartialWrite(module, rdx->getType(), i32, 64,
                                            32);
  builder.CreateCall(partialWrite32,
                     {rdx, llvm::ConstantInt::get(i32, 0),
                      llvm::ConstantInt::get(i64, 0)});
  builder.CreateStore(llvm::ConstantInt::get(i64, 16), r8);
  builder.CreateCall(memsetFn);
  builder.CreateRetVoid();

  runNativeLocalRegisterSSA(module);
  runNativeRegisterInterfaceRewrite(module);

  memsetFn = module.getFunction("memset");
  caller = module.getFunction("memset_i8_wide_zero_caller");
  bool ok = check(memsetFn != nullptr && caller != nullptr,
                  "Win64 wide memset i8 test keeps memset and caller");
  ok &= check(memsetFn != nullptr &&
                  memsetFn->getFunctionType()->getNumParams() == 3 &&
                  memsetFn->getFunctionType()->getParamType(1)->isIntegerTy(8),
              "wide memset declaration keeps i8 second parameter");
  const llvm::CallBase *memsetCall = nullptr;
  if (caller != nullptr) {
    for (const llvm::Instruction &inst : llvm::instructions(*caller)) {
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (call->getCalledFunction() == memsetFn) {
          memsetCall = call;
        }
      }
    }
  }
  const llvm::ConstantInt *valueArg = nullptr;
  if (memsetCall != nullptr && memsetCall->arg_size() == 3) {
    valueArg =
        llvm::dyn_cast<llvm::ConstantInt>(memsetCall->getArgOperand(1));
  }
  ok &= check(memsetCall != nullptr && memsetCall->arg_size() == 3 &&
                  memsetCall->getFunctionType()->getParamType(1)->isIntegerTy(
                      8) &&
                  valueArg != nullptr && valueArg->getBitWidth() == 8 &&
                  valueArg->isZero(),
              "wide memset callsite passes exact i8 0 second argument");
  ok &= check(caller != nullptr && !hasRegisterRead(*caller, rdx),
              "wide memset callsite leaves no RDX register read");
  ok &= check(caller != nullptr &&
                  !llvm::verifyFunction(*caller, &llvm::errs()),
              "wide memset i8 rewritten function verifies");
  return ok;
}

bool testExternalPrototypeI8AndPosixTypes() {
  using ValueType = NativeExternalPrototype::ValueType;
  const NativeExternalPrototypeMap &prototypes =
      defaultNativeExternalPrototypes();
  auto hasParams = [](const NativeExternalPrototype &prototype,
                      std::initializer_list<ValueType> expected) {
    return prototype.TypedParams.size() == expected.size() &&
           std::equal(prototype.TypedParams.begin(),
                      prototype.TypedParams.end(), expected.begin(),
                      expected.end());
  };
  bool ok = true;
  ok &= check(hasParams(prototypes.at("memset"),
                        {ValueType::PointerSized, ValueType::I8,
                         ValueType::PointerSized}) &&
                  prototypes.at("memset").TypedReturn ==
                      ValueType::PointerSized,
              "memset second parameter is I8");
  ok &= check(hasParams(prototypes.at("memchr"),
                        {ValueType::PointerSized, ValueType::I8,
                         ValueType::PointerSized}) &&
                  prototypes.at("memchr").TypedReturn ==
                      ValueType::PointerSized,
              "memchr second parameter is I8");
  struct PosixExpected {
    const char *Name;
    std::initializer_list<ValueType> Params;
  };
  const PosixExpected posix[] = {
      {"close", {ValueType::I32}},
      {"dup", {ValueType::I32}},
      {"dup2", {ValueType::I32, ValueType::I32}},
      {"dup3", {ValueType::I32, ValueType::I32, ValueType::I32}},
      {"fcntl", {ValueType::I32, ValueType::I32}},
      {"fcntl64", {ValueType::I32, ValueType::I32}},
      {"mkostemp", {ValueType::PointerSized, ValueType::I32}},
      {"mkostemp64", {ValueType::PointerSized, ValueType::I32}},
      {"open", {ValueType::PointerSized, ValueType::I32}},
      {"open64", {ValueType::PointerSized, ValueType::I32}},
      {"openat",
       {ValueType::I32, ValueType::PointerSized, ValueType::I32}},
  };
  for (const PosixExpected &expected : posix) {
    const NativeExternalPrototype &prototype = prototypes.at(expected.Name);
    ok &= check(hasParams(prototype, expected.Params) &&
                    prototype.TypedReturn == ValueType::I32,
                std::string(expected.Name) +
                    " has exact typed params and I32 return");
  }

  llvm::Expected<llvm::json::Value> parsed = llvm::json::parse(
      R"({"custom_i8": {"fixed_args": 1, "params": ["i8"], "return": "i8"}})");
  ok &= check(static_cast<bool>(parsed), "i8 prototype JSON parses");
  NativeExternalPrototypeMap custom;
  std::string error;
  const llvm::json::Object *object =
      parsed ? parsed->getAsObject() : nullptr;
  ok &= check(object != nullptr &&
                  parseNativeExternalPrototypesObject(*object, custom, error),
              "i8 typed prototype JSON object parses");
  auto it = custom.find("custom_i8");
  ok &= check(it != custom.end() &&
                  hasParams(it->second, {ValueType::I8}) &&
                  it->second.TypedReturn == ValueType::I8,
              "i8 typed prototype preserves I8 param and return");
  return ok;
}

} // namespace

int main(int argc, char **argv) {
  (void)argc;
  (void)argv;
  std::string winCspec =
      "/sn640/ghidra/Ghidra/Processors/x86/data/languages/x86-64-win.cspec";
  std::string hello =
      "/sn640/NotDec-bin2llvm-Bench/binaries/llvm-test-suite/msvc2022-x64/O2/"
      "hello.exe";
  if (argc >= 2) {
    winCspec = argv[1];
  }
  if (argc >= 3) {
    hello = argv[2];
  }
  std::filesystem::path sysvCspec =
      std::filesystem::path(winCspec).parent_path() / "x86-64-gcc.cspec";

  testWin64Cspec(winCspec, sysvCspec.string());
  testHelloPeImage(hello);
  testWin64ShadowSpaceLocalization(winCspec);
  testWin64VarArgShadowGuard(winCspec);
  testWin64ChkstkProbeFold(winCspec);
  testWin64ChkstkConstantSubFold(winCspec);
  testWin64ChkstkOneHopThunkFold(winCspec);
  testWin64ChkstkProbeGuard(winCspec);
  testWin64MsvcGsCookieCleanupRemovesCheckAndHelpers(winCspec);
  testWin64MsvcGsCookieCleanupSkipsNonMatchingHelper(winCspec);
  testWin64MsvcGsCookieCleanupGuardsSaltAndRcxLiveness(winCspec);
  testWin64MemsetSecondArgumentIsI8(winCspec);
  testWin64MemsetI8WithWide32BitZeroWrite(winCspec);
  testExternalPrototypeI8AndPosixTypes();
  std::cout << "checks: " << PassedChecks << " passed, " << FailedChecks
            << " failed\n";
  return FailedChecks == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
