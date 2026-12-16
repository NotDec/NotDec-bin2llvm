#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/discovery/NativeAnalysis.h"
#include "notdec-bin2llvm/link/NativeAddressResolver.h"
#include "notdec-bin2llvm/link/NativeLinkedImage.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"

#include <LIEF/ELF/enums.hpp>
#include <LIEF/PE/Binary.hpp>
#include <LIEF/PE/Header.hpp>
#include <LIEF/PE/OptionalHeader.hpp>
#include <LIEF/PE/Parser.hpp>
#include <LIEF/PE/Section.hpp>

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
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
  std::cout << "checks: " << PassedChecks << " passed, " << FailedChecks
            << " failed\n";
  return FailedChecks == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
