#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"

#include "llvm/IR/Attributes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/ModRef.h"

#include <string>

namespace notdec::bin2llvm {

namespace {

constexpr llvm::StringLiteral Prefix("notdec.sysreg.");
constexpr llvm::StringLiteral ReadPrefix("notdec.sysreg.read.");
constexpr llvm::StringLiteral WritePrefix("notdec.sysreg.write.");

} // namespace

bool isNativeSysRegIntrinsicName(llvm::StringRef name) {
  return name.starts_with(Prefix);
}

bool isNativeSysRegReadIntrinsicName(llvm::StringRef name) {
  return name.starts_with(ReadPrefix);
}

bool isNativeSysRegWriteIntrinsicName(llvm::StringRef name) {
  return name.starts_with(WritePrefix);
}

bool isNativeFloatingPointControlRegisterName(llvm::StringRef name) {
  return name == "fpcr" || name == "fpsr" || name == "MXCSR";
}

llvm::Function *getOrInsertNativeSysRegReadIntrinsic(llvm::Module &module,
                                                     llvm::StringRef regName,
                                                     llvm::Type *valueType) {
  std::string name = "notdec.sysreg.read." + regName.lower();
  llvm::FunctionType *type =
      llvm::FunctionType::get(valueType, {}, /*isVarArg=*/false);
  llvm::Function *function = llvm::cast<llvm::Function>(
      module.getOrInsertFunction(name, type).getCallee());
  // Reads observe hidden thread-level floating-point environment state.  They
  // must not be treated as readnone (otherwise they could be hoisted across or
  // CSE'd with writes/external calls), but they do not touch normal memory.
  function->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref));
  function->setDoesNotThrow();
  function->setWillReturn();
  return function;
}

llvm::Function *
getOrInsertNativeSysRegWriteIntrinsic(llvm::Module &module,
                                      llvm::StringRef regName,
                                      llvm::Type *valueType) {
  std::string name = "notdec.sysreg.write." + regName.lower();
  llvm::FunctionType *type =
      llvm::FunctionType::get(llvm::Type::getVoidTy(module.getContext()),
                              {valueType}, /*isVarArg=*/false);
  llvm::Function *function = llvm::cast<llvm::Function>(
      module.getOrInsertFunction(name, type).getCallee());
  // Writes are side-effecting only on inaccessible environment state, so DCE
  // must keep them while ordinary memory optimizations can still move across.
  function->setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Mod));
  function->setDoesNotThrow();
  function->setWillReturn();
  return function;
}

} // namespace notdec::bin2llvm
