#include "notdec-bin2llvm/abi/NativeAbi.h"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

namespace {

bool hasParamRegister(
    const std::vector<notdec::bin2llvm::NativeAbiParamEntry> &entries,
    const std::string &name) {
  for (const notdec::bin2llvm::NativeAbiParamEntry &entry : entries) {
    if (entry.Storage.Kind ==
            notdec::bin2llvm::NativeAbiStorageKind::Register &&
        entry.Storage.Name == name) {
      return true;
    }
  }
  return false;
}

const notdec::bin2llvm::NativeAbiParamEntry *findParamRegister(
    const std::vector<notdec::bin2llvm::NativeAbiParamEntry> &entries,
    const std::string &name) {
  for (const notdec::bin2llvm::NativeAbiParamEntry &entry : entries) {
    if (entry.Storage.Kind ==
            notdec::bin2llvm::NativeAbiStorageKind::Register &&
        entry.Storage.Name == name) {
      return &entry;
    }
  }
  return nullptr;
}

bool hasEffectRegister(const notdec::bin2llvm::NativeAbiSpec &abi,
                       notdec::bin2llvm::NativeAbiEffectKind kind,
                       const std::string &name) {
  for (const notdec::bin2llvm::NativeAbiEffect &effect : abi.Effects) {
    if (effect.Kind == kind &&
        effect.Storage.Kind ==
            notdec::bin2llvm::NativeAbiStorageKind::Register &&
        effect.Storage.Name == name) {
      return true;
    }
  }
  return false;
}

bool expect(bool condition, const std::string &message) {
  if (condition) {
    return true;
  }
  std::cerr << message << '\n';
  return false;
}

} // namespace

bool testAArch64Cspec(const char *path) {
  std::string errorMessage;
  std::optional<notdec::bin2llvm::NativeAbiSpec> abi =
      notdec::bin2llvm::parseGhidraCspecDefaultAbi(path, errorMessage);
  if (!abi) {
    std::cerr << errorMessage << '\n';
    return false;
  }

  bool ok = true;
  ok &= expect(abi->PrototypeName == "__cdecl",
               "unexpected AArch64 default prototype name");
  ok &= expect(abi->StackPointerRegister == "sp",
               "AArch64 stack pointer is not sp");
  ok &= expect(!hasParamRegister(abi->Inputs, "x8"),
               "AArch64 hiddenret input x8 was not skipped");

  std::vector<std::string> integerInputs;
  std::vector<std::string> floatInputs;
  for (const notdec::bin2llvm::NativeAbiParamEntry &entry : abi->Inputs) {
    if (entry.Storage.Kind !=
        notdec::bin2llvm::NativeAbiStorageKind::Register) {
      continue;
    }
    if (entry.MetaType == "float") {
      floatInputs.push_back(entry.Storage.Name);
    } else {
      integerInputs.push_back(entry.Storage.Name);
    }
  }
  ok &= expect(!integerInputs.empty() && integerInputs.front() == "x0",
               "AArch64 first integer input is not x0");
  ok &= expect(integerInputs.size() >= 2 && integerInputs[1] == "x1",
               "AArch64 second integer input is not x1");
  const std::vector<std::string> expectedFloatInputs = {
      "q0", "q1", "q2", "q3", "q4", "q5", "q6", "q7"};
  ok &= expect(floatInputs == expectedFloatInputs,
               "AArch64 float inputs are not q0..q7");
  for (const std::string &name : expectedFloatInputs) {
    const notdec::bin2llvm::NativeAbiParamEntry *entry =
        findParamRegister(abi->Inputs, name);
    ok &= expect(entry != nullptr && entry->MetaType == "float",
                 "AArch64 float input is not marked float: " + name);
  }

  std::vector<std::string> integerOutputs;
  std::vector<std::string> floatOutputs;
  for (const notdec::bin2llvm::NativeAbiParamEntry &entry : abi->Outputs) {
    if (entry.Storage.Kind !=
        notdec::bin2llvm::NativeAbiStorageKind::Register) {
      continue;
    }
    if (entry.MetaType == "float") {
      floatOutputs.push_back(entry.Storage.Name);
    } else {
      integerOutputs.push_back(entry.Storage.Name);
    }
  }
  const std::vector<std::string> expectedFloatOutputs = {"q0", "q1", "q2",
                                                         "q3"};
  ok &= expect(floatOutputs == expectedFloatOutputs,
               "AArch64 float outputs are not q0..q3");
  const std::vector<std::string> expectedIntegerOutputs = {"x0", "x1"};
  ok &= expect(integerOutputs == expectedIntegerOutputs,
               "AArch64 integer outputs are not x0/x1");
  ok &= expect(hasEffectRegister(
                   *abi,
                   notdec::bin2llvm::NativeAbiEffectKind::Unaffected, "x29"),
               "missing AArch64 unaffected x29");

  llvm::LLVMContext context;
  llvm::Module module("native-abi-aarch64-cspec-test", context);
  notdec::bin2llvm::attachNativeAbiMetadata(module, *abi);
  if (llvm::verifyModule(module, &llvm::errs())) {
    std::cerr << "module verification failed after AArch64 ABI metadata\n";
    return false;
  }
  return ok;
}

int main(int argc, char **argv) {
  if (argc != 2 && argc != 3) {
    std::cerr << "usage: " << argv[0]
              << " <x86-64-gcc.cspec> [AArch64.cspec]\n";
    return EXIT_FAILURE;
  }

  std::string errorMessage;
  std::optional<notdec::bin2llvm::NativeAbiSpec> abi =
      notdec::bin2llvm::parseGhidraCspecDefaultAbi(argv[1], errorMessage);
  if (!abi) {
    std::cerr << errorMessage << '\n';
    return EXIT_FAILURE;
  }

  bool ok = true;
  ok &= expect(abi->PrototypeName == "__stdcall",
               "unexpected default prototype name");
  ok &= expect(abi->StackPointerRegister == "RSP",
               "missing stack pointer register");
  ok &= expect(hasParamRegister(abi->Inputs, "RDI"), "missing input RDI");
  ok &= expect(hasParamRegister(abi->Inputs, "RSI"), "missing input RSI");
  ok &= expect(hasParamRegister(abi->Inputs, "RDX"), "missing input RDX");
  ok &= expect(hasParamRegister(abi->Inputs, "RCX"), "missing input RCX");
  ok &= expect(hasParamRegister(abi->Inputs, "R8"), "missing input R8");
  ok &= expect(hasParamRegister(abi->Inputs, "R9"), "missing input R9");
  ok &= expect(hasParamRegister(abi->Outputs, "RAX"), "missing output RAX");
  ok &= expect(hasParamRegister(abi->Outputs, "RDX"), "missing output RDX");
  const notdec::bin2llvm::NativeAbiParamEntry *xmm0Input =
      findParamRegister(abi->Inputs, "XMM0_Qa");
  ok &= expect(xmm0Input != nullptr, "missing float input XMM0_Qa");
  if (xmm0Input != nullptr) {
    ok &= expect(xmm0Input->MetaType == "float",
                 "XMM0_Qa input is not marked float");
    ok &= expect(xmm0Input->MinSize == 4 && xmm0Input->MaxSize == 8,
                 "XMM0_Qa input has unexpected size range");
  }
  const notdec::bin2llvm::NativeAbiParamEntry *xmm0Output =
      findParamRegister(abi->Outputs, "XMM0_Qa");
  ok &= expect(xmm0Output != nullptr, "missing float output XMM0_Qa");
  if (xmm0Output != nullptr) {
    ok &= expect(xmm0Output->MetaType == "float",
                 "XMM0_Qa output is not marked float");
  }
  ok &= expect(hasEffectRegister(*abi,
                                 notdec::bin2llvm::NativeAbiEffectKind::
                                     Unaffected,
                                 "RBX"),
               "missing unaffected RBX");
  ok &= expect(hasEffectRegister(*abi,
                                 notdec::bin2llvm::NativeAbiEffectKind::
                                     Unaffected,
                                 "R15"),
               "missing unaffected R15");
  ok &= expect(hasEffectRegister(*abi,
                                 notdec::bin2llvm::NativeAbiEffectKind::
                                     KilledByCall,
                                 "RAX"),
               "missing killedbycall RAX");
  ok &= expect(hasEffectRegister(*abi,
                                 notdec::bin2llvm::NativeAbiEffectKind::
                                     KilledByCall,
                                 "XMM0"),
               "missing killedbycall XMM0");
  if (!ok) {
    return EXIT_FAILURE;
  }

  llvm::LLVMContext context;
  llvm::Module module("native-abi-cspec-test", context);
  notdec::bin2llvm::attachNativeAbiMetadata(module, *abi);
  if (llvm::verifyModule(module, &llvm::errs())) {
    std::cerr << "module verification failed after ABI metadata\n";
    return EXIT_FAILURE;
  }

  std::string aarch64Path;
  if (argc == 3) {
    aarch64Path = argv[2];
  } else {
    std::filesystem::path x86Path(argv[1]);
    std::filesystem::path candidate =
        x86Path.parent_path().parent_path().parent_path().parent_path() /
        "AARCH64/data/languages/AARCH64.cspec";
    aarch64Path = candidate.string();
  }
  std::error_code ec;
  if (!std::filesystem::exists(aarch64Path, ec)) {
    std::cerr << "skipping AArch64 cspec (not found: " << aarch64Path
              << ")\n";
    return EXIT_SUCCESS;
  }
  if (!testAArch64Cspec(aarch64Path.c_str())) {
    return EXIT_FAILURE;
  }

  return EXIT_SUCCESS;
}
