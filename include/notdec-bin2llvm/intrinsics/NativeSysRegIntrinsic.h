#pragma once

#include "llvm/ADT/StringRef.h"

namespace llvm {
class Function;
class Module;
class Type;
} // namespace llvm

namespace notdec::bin2llvm {

// Hardware floating-point control/status system registers (AArch64 fpcr/fpsr
// and x86/x86_64 MXCSR).  They are thread-level floating-point environment
// state rather than ABI data registers: reads and writes stay as explicit
// inaccessible-memory intrinsics so they are ordered with each other and with
// external calls such as fesetround(), while never entering register parameter
// or return-slot propagation.
bool isNativeSysRegIntrinsicName(llvm::StringRef name);
bool isNativeSysRegReadIntrinsicName(llvm::StringRef name);
bool isNativeSysRegWriteIntrinsicName(llvm::StringRef name);
bool isNativeFloatingPointControlRegisterName(llvm::StringRef name);

// notdec.sysreg.read.<reg>() -> valueType
//   memory(inaccessiblemem: read), nounwind, willreturn
llvm::Function *getOrInsertNativeSysRegReadIntrinsic(llvm::Module &module,
                                                     llvm::StringRef regName,
                                                     llvm::Type *valueType);

// notdec.sysreg.write.<reg>(valueType) -> void
//   memory(inaccessiblemem: write), nounwind, willreturn
llvm::Function *
getOrInsertNativeSysRegWriteIntrinsic(llvm::Module &module,
                                      llvm::StringRef regName,
                                      llvm::Type *valueType);

} // namespace notdec::bin2llvm
