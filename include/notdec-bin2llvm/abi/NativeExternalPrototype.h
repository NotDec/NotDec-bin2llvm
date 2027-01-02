#pragma once

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace notdec::bin2llvm {

// 用户声明的寄存器槽位：寄存器名 + 位宽。宽度为 0 时按寄存器名推断
// （XMM=128、YMM=256、ZMM=512，其它按寄存器 global 的整宽）。
struct NativeRegisterSlotSpec {
  std::string Register;
  unsigned Width = 0;
};

// 用户按函数钉死的输入/输出寄存器（配置 `functions[].signature`）。
struct NativeSignaturePin {
  std::optional<std::vector<NativeRegisterSlotSpec>> Params;
  std::optional<std::vector<NativeRegisterSlotSpec>> Returns;
};

// 单个调用点的语义覆盖（配置/语义提示文件的 `callsites[]`）。这些信息静态
// 无法从二进制恢复：变参调用点的精确实参个数、间接调用点的寄存器接口、
// 单个调用点的 noreturn 等。
struct NativeCallsiteHint {
  std::string Caller;
  std::string Callee;
  std::string Block;
  bool Indirect = false;
  unsigned Occurrence = 0;
  std::optional<unsigned> FuncOccurrence;
  std::optional<unsigned> VarArgIntArgs;
  std::optional<unsigned> VarArgFloatArgs;
  // 该调用点栈实参区精确字节数 D（须为 8 的倍数，未填时由
  // VarArgIntArgs/VarArgFloatArgs + 外部原型按 SysV ABI 推导）。
  std::optional<uint64_t> StackArgBytes;
  std::optional<std::vector<NativeRegisterSlotSpec>> Params;
  std::optional<std::vector<NativeRegisterSlotSpec>> Returns;
  // 不透明调用点（间接调用或声明调用）前后保持不变的寄存器槽位。与
  // Returns 互斥；绝不允许覆盖已定义内部函数由 IR 静态求得的效应。
  std::optional<std::vector<NativeRegisterSlotSpec>> Preserves;
  std::optional<bool> NoReturn;
};

// External library prototypes used by native register SSA.  These are not
// recovered program prototypes; they are trusted declarations for known imported
// functions such as libc calls.  The storage-independent type is lowered through
// the active ABI when SummarySSA rewrites call signatures.
struct NativeExternalPrototype {
  enum class ValueType {
    I8,
    I32,
    I64,
    // Width comes from the LLVM module DataLayout.  This covers pointer
    // returns/arguments and C ABI long/size_t on ILP32 vs LP64 targets.
    PointerSized,
    Float,
    Double,
    // x86 ELF SysV long double: 80-bit x87 payload, passed through the stack
    // and returned in ST0.  Other long double ABIs are intentionally excluded.
    LongDouble,
    // 128-bit 值走 SSE/XMM 通道（SysV 下 `__m128`、`struct {double,double}` 这类
    // 返回；LLVM 侧用 i128 表示）。用于声明"这个 callee 真的返回完整 128 位"，
    // 让寄存器 SSA 不再把高 64 位落成 unknown。
    Vector128,
  };

  unsigned FixedArgs = 0;
  bool VarArg = false;
  bool NoReturn = false;
  unsigned MaxReturnRegisters = 1;
  std::vector<ValueType> TypedParams;
  std::optional<ValueType> TypedReturn;
  // Optional upper bound for bounded varargs such as open(path, flags[, mode]).
  // Zero means unbounded.
  unsigned MaxArgs = 0;
  // 显式声明这个 callee 在哪些寄存器、多少位里返回值。非空时优先于
  // TypedReturn / MaxReturnRegisters（一个 callee 可以同时在多个寄存器里返回）。
  std::vector<NativeRegisterSlotSpec> ReturnSlots;
  // 可选调用约定。空串表示沿用模块/ABI 默认；接受
  // ""/"sysv"/"cdecl"/"stdcall"/"fastcall"/"win64"，其它值解析报错。
  std::string CallingConvention;
  // 可选的非标准寄存器传参槽（与 `returns` 同形）。为空时按 ABI 推断。
  std::vector<NativeRegisterSlotSpec> ParamSlots;
};

using NativeExternalPrototypeMap =
    std::map<std::string, NativeExternalPrototype, std::less<>>;

const NativeExternalPrototypeMap &defaultNativeExternalPrototypes();

const NativeExternalPrototype *
lookupNativeExternalPrototype(const NativeExternalPrototypeMap &prototypes,
                              llvm::StringRef name);

// Shared forbidden-register predicate for preserves declarations.  A preserve
// slot asserts that the callee leaves a register value unchanged across a
// call; stack-pointer, flags/condition-code, and TLS/segment-base registers
// are outside that contract and must be rejected uniformly by config parsing,
// function-claim validation, and the mask layer (case-insensitive).
inline bool isForbiddenPreservesRegisterName(llvm::StringRef Name) {
  static const char *const Forbidden[] = {
      // Stack pointer family.
      "RSP", "ESP", "SP", "SPL",
      // Flags / condition codes / lifted flag temporaries.
      "CF", "OF", "SF", "ZF", "PF", "DF", "AF", "EFLAGS", "RFLAGS",
      "NG", "ZR", "CY", "OV", "SHIFT_CARRY", "TMPCY", "TMPOV",
      "TMPNG", "TMPZR",
      // TLS / segment base registers.
      "FS_OFFSET", "GS_OFFSET", "TPIDR_EL0", "TPIDRRO_EL0",
  };
  for (const char *Entry : Forbidden) {
    llvm::StringRef ForbiddenName(Entry);
    if (Name.size() != ForbiddenName.size()) {
      continue;
    }
    bool Equal = true;
    for (size_t Index = 0; Index < Name.size(); ++Index) {
      char Left = Name[Index];
      char Right = ForbiddenName[Index];
      if (Left >= 'a' && Left <= 'z') {
        Left = static_cast<char>(Left - 'a' + 'A');
      }
      if (Right >= 'a' && Right <= 'z') {
        Right = static_cast<char>(Right - 'a' + 'A');
      }
      if (Left != Right) {
        Equal = false;
        break;
      }
    }
    if (Equal) {
      return true;
    }
  }
  return false;
}

std::optional<NativeExternalPrototypeMap>
loadNativeExternalPrototypesJson(llvm::StringRef path,
                                 std::string &errorMessage);

// 仅加载 JSON 文件本身显式声明的外部原型条目（不预填内置默认表），
// 用于按顺序叠加多个库级原型文件及内联覆盖。
std::optional<NativeExternalPrototypeMap>
loadNativeExternalPrototypesFileJson(llvm::StringRef path,
                                     std::string &errorMessage);

// 解析内联的外部原型映射（JSON object 的 key 是符号名，value 是原型对象），
// 结果合并进 prototypes（同名条目覆盖）。失败时 errorMessage 带符号名前缀。
bool parseNativeExternalPrototypesObject(
    const llvm::json::Object &object,
    NativeExternalPrototypeMap &prototypes,
    std::string &errorMessage);

} // namespace notdec::bin2llvm
