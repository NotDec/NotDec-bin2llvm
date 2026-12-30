#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdint>
#include <optional>
#include <string>

namespace notdec::bin2llvm {
namespace {

using Prototype = NativeExternalPrototype;
using ValueType = NativeExternalPrototype::ValueType;

bool parseValueType(llvm::StringRef text, ValueType &type) {
  if (text == "i8") {
    type = ValueType::I8;
    return true;
  }
  if (text == "i32" || text == "int" || text == "pid_t") {
    type = ValueType::I32;
    return true;
  }
  if (text == "i64") {
    type = ValueType::I64;
    return true;
  }
  if (text == "ptr" || text == "pointer" || text == "size_t" ||
      text == "ssize_t" || text == "long" || text == "ulong") {
    type = ValueType::PointerSized;
    return true;
  }
  if (text == "float") {
    type = ValueType::Float;
    return true;
  }
  if (text == "double") {
    type = ValueType::Double;
    return true;
  }
  if (text == "long_double") {
    type = ValueType::LongDouble;
    return true;
  }
  if (text == "xmm128" || text == "i128" || text == "f128" ||
      text == "vector128" || text == "__m128") {
    type = ValueType::Vector128;
    return true;
  }
  return false;
}

bool readString(const llvm::json::Object &object, llvm::StringRef key,
                std::string &value, std::string &errorMessage) {
  if (std::optional<llvm::StringRef> text = object.getString(key)) {
    value = text->str();
    return true;
  }
  if (object.get(key) != nullptr) {
    errorMessage = (key + " must be string").str();
    return false;
  }
  return true;
}

bool readUnsigned(const llvm::json::Object &object, llvm::StringRef key,
                  unsigned &value, std::string &errorMessage) {
  if (std::optional<int64_t> number = object.getInteger(key)) {
    if (*number < 0) {
      errorMessage = (key + " must be non-negative").str();
      return false;
    }
    value = static_cast<unsigned>(*number);
  }
  return true;
}

bool readBool(const llvm::json::Object &object, llvm::StringRef key,
              bool &value, std::string &errorMessage) {
  if (std::optional<bool> boolean = object.getBoolean(key)) {
    value = *boolean;
    return true;
  }
  if (object.get(key) != nullptr) {
    errorMessage = (key + " must be boolean").str();
    return false;
  }
  return true;
}

bool readTypeArray(const llvm::json::Object &object, llvm::StringRef key,
                   std::vector<ValueType> &types,
                   std::string &errorMessage) {
  const llvm::json::Array *array = object.getArray(key);
  if (array == nullptr) {
    return true;
  }
  for (const llvm::json::Value &entry : *array) {
    std::optional<llvm::StringRef> text = entry.getAsString();
    if (!text) {
      errorMessage = (key + " entries must be strings").str();
      return false;
    }
    ValueType type;
    if (!parseValueType(*text, type)) {
      errorMessage = ("unknown type in " + key + ": " + *text).str();
      return false;
    }
    types.push_back(type);
  }
  return true;
}

bool readRegisterSlotArray(const llvm::json::Object &object,
                           llvm::StringRef key,
                           std::vector<NativeRegisterSlotSpec> &specs,
                           std::string &errorMessage) {
  const llvm::json::Array *array = object.getArray(key);
  if (array == nullptr) {
    if (object.get(key) != nullptr) {
      errorMessage = (key + " must be an array").str();
      return false;
    }
    return true;
  }
  for (const llvm::json::Value &entry : *array) {
    NativeRegisterSlotSpec spec;
    if (std::optional<llvm::StringRef> text = entry.getAsString()) {
      spec.Register = text->str();
    } else if (const llvm::json::Object *slot = entry.getAsObject()) {
      if (!readString(*slot, "register", spec.Register, errorMessage)) {
        return false;
      }
      if (spec.Register.empty()) {
        errorMessage = (key + " entries need a non-empty register").str();
        return false;
      }
      if (!readUnsigned(*slot, "width", spec.Width, errorMessage)) {
        return false;
      }
    } else {
      errorMessage = (key + " entries must be strings or objects").str();
      return false;
    }
    if (spec.Register.empty()) {
      errorMessage = (key + " entries need a non-empty register").str();
      return false;
    }
    specs.push_back(std::move(spec));
  }
  return true;
}

bool isKnownCallingConvention(llvm::StringRef text) {
  return text.empty() || text == "sysv" || text == "cdecl" ||
         text == "stdcall" || text == "fastcall" || text == "win64";
}

std::optional<Prototype> parsePrototype(const llvm::json::Object &object,
                                        std::string &errorMessage) {
  Prototype prototype;
  if (!readUnsigned(object, "fixed_args", prototype.FixedArgs, errorMessage) ||
      !readBool(object, "vararg", prototype.VarArg, errorMessage) ||
      !readBool(object, "noreturn", prototype.NoReturn, errorMessage) ||
      !readUnsigned(object, "max_return_registers",
                    prototype.MaxReturnRegisters, errorMessage) ||
      !readUnsigned(object, "max_args", prototype.MaxArgs, errorMessage) ||
      !readTypeArray(object, "params", prototype.TypedParams, errorMessage) ||
      !readRegisterSlotArray(object, "returns", prototype.ReturnSlots,
                             errorMessage) ||
      !readRegisterSlotArray(object, "param_slots", prototype.ParamSlots,
                             errorMessage) ||
      !readString(object, "calling_convention",
                  prototype.CallingConvention, errorMessage)) {
    return std::nullopt;
  }
  if (!isKnownCallingConvention(prototype.CallingConvention)) {
    errorMessage = "unknown calling_convention: " + prototype.CallingConvention +
                   " (expected sysv/cdecl/stdcall/fastcall/win64)";
    return std::nullopt;
  }
  if (!prototype.ReturnSlots.empty() &&
      (prototype.TypedReturn.has_value() || prototype.NoReturn ||
       object.get("max_return_registers") != nullptr)) {
    errorMessage = "returns cannot be combined with return/noreturn/"
                   "max_return_registers";
    return std::nullopt;
  }

  if (std::optional<llvm::StringRef> returnText = object.getString("return")) {
    if (*returnText != "void") {
      ValueType type;
      if (!parseValueType(*returnText, type)) {
        errorMessage = ("unknown return type: " + *returnText).str();
        return std::nullopt;
      }
      prototype.TypedReturn = type;
      prototype.MaxReturnRegisters = prototype.NoReturn ? 0 : 1;
    } else {
      prototype.TypedReturn.reset();
      prototype.MaxReturnRegisters = 0;
    }
  }

  if (!prototype.TypedParams.empty()) {
    prototype.FixedArgs = static_cast<unsigned>(prototype.TypedParams.size());
  }
  if (prototype.MaxArgs != 0 && prototype.MaxArgs < prototype.FixedArgs) {
    errorMessage = "max_args must be >= fixed_args";
    return std::nullopt;
  }
  if (prototype.NoReturn) {
    prototype.MaxReturnRegisters = 0;
  }
  return prototype;
}

bool loadPrototypeObject(const llvm::json::Object &object,
                         NativeExternalPrototypeMap &prototypes,
                         std::string &errorMessage) {
  std::optional<llvm::StringRef> name = object.getString("name");
  if (!name || name->empty()) {
    errorMessage = "prototype entry missing non-empty name";
    return false;
  }
  std::optional<Prototype> prototype = parsePrototype(object, errorMessage);
  if (!prototype) {
    errorMessage = name->str() + ": " + errorMessage;
    return false;
  }
  prototypes[name->str()] = std::move(*prototype);
  return true;
}

bool loadPrototypeMap(const llvm::json::Object &object,
                      NativeExternalPrototypeMap &prototypes,
                      std::string &errorMessage) {
  for (const auto &entry : object) {
    const llvm::json::Object *prototypeObject = entry.second.getAsObject();
    if (prototypeObject == nullptr) {
      errorMessage = "prototype map value must be object: " + entry.first.str();
      return false;
    }
    std::optional<Prototype> prototype =
        parsePrototype(*prototypeObject, errorMessage);
    if (!prototype) {
      errorMessage = entry.first.str() + ": " + errorMessage;
      return false;
    }
    prototypes[entry.first.str()] = std::move(*prototype);
  }
  return true;
}

bool loadPrototypeArray(const llvm::json::Array &array,
                        NativeExternalPrototypeMap &prototypes,
                        std::string &errorMessage) {
  for (const llvm::json::Value &entry : array) {
    const llvm::json::Object *object = entry.getAsObject();
    if (object == nullptr) {
      errorMessage = "prototype array entries must be objects";
      return false;
    }
    if (!loadPrototypeObject(*object, prototypes, errorMessage)) {
      return false;
    }
  }
  return true;
}

std::optional<NativeExternalPrototypeMap>
loadPrototypeJsonFile(llvm::StringRef path,
                      NativeExternalPrototypeMap prototypes,
                      std::string &errorMessage) {
  auto buffer = llvm::MemoryBuffer::getFile(path);
  if (!buffer) {
    errorMessage = "failed to read " + path.str() + ": " +
                   buffer.getError().message();
    return std::nullopt;
  }

  auto parsed = llvm::json::parse(buffer.get()->getBuffer());
  if (!parsed) {
    std::string message;
    llvm::raw_string_ostream os(message);
    llvm::logAllUnhandledErrors(parsed.takeError(), os, "");
    errorMessage = "failed to parse " + path.str() + ": " + message;
    return std::nullopt;
  }

  if (const llvm::json::Object *root = parsed->getAsObject()) {
    if (const llvm::json::Array *array = root->getArray("prototypes")) {
      if (!loadPrototypeArray(*array, prototypes, errorMessage)) {
        errorMessage = path.str() + ": " + errorMessage;
        return std::nullopt;
      }
      return prototypes;
    }
    if (!loadPrototypeMap(*root, prototypes, errorMessage)) {
      errorMessage = path.str() + ": " + errorMessage;
      return std::nullopt;
    }
    return prototypes;
  }
  if (const llvm::json::Array *array = parsed->getAsArray()) {
    if (!loadPrototypeArray(*array, prototypes, errorMessage)) {
      errorMessage = path.str() + ": " + errorMessage;
      return std::nullopt;
    }
    return prototypes;
  }

  errorMessage = path.str() + ": root must be object or array";
  return std::nullopt;
}

} // namespace

const NativeExternalPrototypeMap &defaultNativeExternalPrototypes() {
  static const NativeExternalPrototypeMap prototypes = {
      {"acos", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"acosf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"acosh", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"aprintf",
       {2,
        true,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"__assert_fail", {4, false, true}},
      {"__ctype_b_loc", {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__ctype_get_mb_cur_max",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__ctype_tolower_loc",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__ctype_toupper_loc",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__cxa_atexit", {3, false, false}},
      {"__cxa_finalize", {1, false, false}},
      {"__errno_location",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__explicit_bzero_chk", {3, false, false}},
      {"__fdelt_chk", {1, false, false}},
      // <stdio_ext.h>：__fpurge 为 void，其余返回 size_t/int；缺失时
      // 未知外部函数按 0 参处理会静默丢掉透传的 FILE* 实参。
      {"__fbufsize",
       {1, false, false, 1, {}, ValueType::PointerSized}},
      {"__flbf", {1, false, false, 1, {}, ValueType::I32}},
      {"__fpending",
       {1, false, false, 1, {}, ValueType::PointerSized}},
      {"__fpurge", {1, false, false, 0}},
      {"__freadable", {1, false, false, 1, {}, ValueType::I32}},
      {"__freading", {1, false, false, 1, {}, ValueType::I32}},
      {"__fwritable", {1, false, false, 1, {}, ValueType::I32}},
      {"__fwriting", {1, false, false, 1, {}, ValueType::I32}},
      {"__fgets_chk", {4, false, false}},
      {"__fprintf_chk", {3, true, false}},
      {"__getdelim", {4, false, false}},
      {"__isoc23_sscanf", {2, true, false}},
      {"__isoc23_strtol", {3, false, false}},
      {"__isoc23_strtoll", {3, false, false}},
      {"__isoc23_strtoul", {3, false, false}},
      {"__isoc23_strtoull", {3, false, false}},
      {"__isoc99_sscanf", {2, true, false}},
      {"__libc_current_sigrtmax", {0, false, false, 1, {}, ValueType::I32}},
      {"__libc_current_sigrtmin", {0, false, false, 1, {}, ValueType::I32}},
      {"__longjmp_chk", {2, false, true}},
      {"__memcpy_chk", {4, false, false}},
      {"__memmove_chk", {4, false, false}},
      {"__memset_chk", {4, false, false}},
      {"__open64_2", {2, false, false}},
      {"__printf_chk", {2, true, false}},
      {"__asprintf_chk", {3, true, false}},
      {"__poll_chk", {4, false, false}},
      {"__read_chk", {4, false, false}},
      {"__register_atfork", {4, false, false}},
      {"__sched_cpucount", {2, false, false}},
      {"__snprintf_chk", {5, true, false}},
      {"__sprintf_chk", {4, true, false, 1, {}, ValueType::I32}},
      {"__strcat_chk", {3, false, false}},
      {"__strcpy_chk", {3, false, false}},
      {"__strncpy_chk", {4, false, false}},
      {"__sigsetjmp", {2, false, false}},
      {"__syslog_chk", {2, true, false}},
      {"__sysconf", {1, false, false}},
      {"__stack_chk_fail", {0, false, true}},
      {"__tls_get_addr", {1, false, false}},
      {"__vasprintf_chk", {4, false, false}},
      {"__vfprintf_chk", {4, false, false}},
      {"__vsnprintf_chk", {6, false, false}},
      {"__xpg_strerror_r", {3, false, false}},
      {"_exit", {1, false, true}},
      // noreturn 家族：不补的话，"调用后的 ret / 后续指令"会被当成可达，
      // 出口的 ABI 输出寄存器只能拿到 unknown（如 _Unwind_Resume 之后的 ret）。
      {"_Unwind_Resume", {1, false, true}},
      {"_Unwind_Resume_or_Rethrow", {1, false, true}},
      {"__cxa_throw", {3, false, true}},
      {"__cxa_rethrow", {0, false, true}},
      {"__cxa_call_terminate", {1, false, true}},
      {"__cxa_bad_cast", {0, false, true}},
      {"__cxa_bad_typeid", {0, false, true}},
      {"_ZSt9terminatev", {0, false, true}},
      {"_ZSt10unexpectedv", {0, false, true}},
      {"_ZSt17__throw_bad_allocv", {0, false, true}},
      {"_ZSt19__throw_logic_errorPKc", {1, false, true}},
      {"_ZSt20__throw_length_errorPKc", {1, false, true}},
      {"_ZSt20__throw_out_of_rangePKc", {1, false, true}},
      {"_ZSt21__throw_bad_exceptionv", {0, false, true}},
      {"_ZSt25__throw_bad_function_callv", {0, false, true}},
      {"_ZSt28__throw_bad_array_new_lengthv", {0, false, true}},
      {"_ZSt16__throw_bad_castv", {0, false, true}},
      {"_ZSt18__throw_bad_typeidv", {0, false, true}},
      {"_ZSt20__throw_system_errori", {1, false, true}},
      {"_ZSt24__throw_out_of_range_fmtPKcz", {1, true, true}},
      // 标准 C++ Itanium ABI 的 operator new/delete。delete 是 void：
      // MaxReturnRegisters == 0 让接口重建不为它补"观察到的"返回槽。
      {"_ZdaPv", {1, false, false, 0}},
      {"_ZdaPvm", {2, false, false, 0}},
      {"_ZdlPv", {1, false, false, 0}},
      {"_ZdlPvm", {2, false, false, 0}},
      {"_Znam",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}},
      {"_Znwm",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}},
      // 标准 libstdc++ 红黑树/异常/不抛异常分配器符号。void 的删除与树
      // 重平衡入口不补返回槽；查询/递增/递减都返回节点指针。
      {"_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_",
       {4, false, false, 0}},
      {"_ZNSt9exceptionD2Ev", {1, false, false, 0}},
      {"_ZdlPvRKSt9nothrow_t", {2, false, false, 0}},
      {"_ZnwmRKSt9nothrow_t",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"_ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}},
      {"_ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}},
      {"_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}},
      {"_ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}},
      // libstdc++ 哈希表扩容策略查询：返回 std::pair<bool, size_t>（16B），
      // SysV 下由 {RAX, RDX} 两个整型寄存器承载，不能按单返回槽处理。
      {"_ZNKSt8__detail20_Prime_rehash_policy14_M_need_rehashEmmm",
       {4,
        false,
        false,
        2,
        {ValueType::I64, ValueType::I64, ValueType::I64, ValueType::I64},
        std::nullopt,
        0,
        {{"RAX", 64}, {"RDX", 64}}}},
      // libgcc 128 位整除/取模：SysV x86_64 下 4 个 i64 实参，128 位结果
      // 由 {RAX, RDX} 两个寄存器返回。这些名称是 x86-64 的写法；
      // 其它 ABI（如 AAPCS64）下由 mapLegacyX86ReturnRegisterForAbi 按
      // 位置映射到该 ABI 的整数输出寄存器（x0/x1）。
      {"__divti3",
       {4,
        false,
        false,
        2,
        {ValueType::I64, ValueType::I64, ValueType::I64, ValueType::I64},
        std::nullopt,
        0,
        {{"RAX", 64}, {"RDX", 64}}}},
      {"__modti3",
       {4,
        false,
        false,
        2,
        {ValueType::I64, ValueType::I64, ValueType::I64, ValueType::I64},
        std::nullopt,
        0,
        {{"RAX", 64}, {"RDX", 64}}}},
      {"__udivti3",
       {4,
        false,
        false,
        2,
        {ValueType::I64, ValueType::I64, ValueType::I64, ValueType::I64},
        std::nullopt,
        0,
        {{"RAX", 64}, {"RDX", 64}}}},
      {"__umodti3",
       {4,
        false,
        false,
        2,
        {ValueType::I64, ValueType::I64, ValueType::I64, ValueType::I64},
        std::nullopt,
        0,
        {{"RAX", 64}, {"RDX", 64}}}},
      {"asin", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"asinf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"asinh", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"atan", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"atan2",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"atan2f",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"atanf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"atanh", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"cbrt", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"cbrtf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"ceil", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"ceilf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"copysign",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"copysignf",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"cosf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"cosh", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"coshf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"erf", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"erfc", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"exp2", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"exp2f", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"expf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"expm1", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"expm1f", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"fabs", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"fabsf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"fdim",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"floor", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"floorf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"fmax",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"fmaxf",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"fmin",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"fminf",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"fmod",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"fmodf",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"hypot",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"hypotf",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"lgamma", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"log10", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"log10f", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"log1p", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"log1pf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"log2", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"log2f", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"logf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"nearbyint", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"nearbyintf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"nextafter",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"powf",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"pthread_exit", {1, false, true}},
      {"longjmp", {2, false, true}},
      {"_longjmp", {2, false, true}},
      {"remainder",
       {0, false, false, 1, {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"remainderf",
       {0, false, false, 1, {ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"rint", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"rintf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"round", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"roundf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"siglongjmp", {2, false, true}},
      {"__assert_perror_fail", {5, false, true}},
      {"__assert", {3, false, true}},
      {"abort", {0, false, true}},
      {"ERR_error_string_n", {3, false}},
      {"ERR_clear_error", {0, false}},
      {"ERR_get_error", {0, false}},
      {"ERR_peek_last_error", {0, false}},
      {"ERR_print_errors_fp", {1, false}},
      {"ERR_reason_error_string", {1, false}},
      {"OPENSSL_init_crypto", {2, false}},
      {"OPENSSL_init_ssl", {2, false}},
      {"BN_sub", {3, false}},
      {"access", {2, false}},
      {"accept", {3, false}},
      {"accept4", {4, false}},
      {"alarm", {1, false}},
      {"arc4random", {0, false}},
      {"arc4random_buf", {2, false}},
      {"bind", {3, false}},
      {"calloc", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"chdir", {1, false}},
      {"chmod", {2, false}},
      {"chown", {3, false}},
      {"chroot", {1, false}},
      {"clock_gettime", {2, false}},
      {"clock_getres", {2, false}},
      {"close", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"closedir", {1, false}},
      {"closelog", {0, false}},
      {"cfmakeraw", {1, false}},
      {"connect", {3, false}},
      {"cos", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"EC_GROUP_get_order", {3, false}},
      {"EC_KEY_set_private_key", {2, false}},
      {"dcgettext", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"dirfd", {1, false}},
      {"dlclose", {1, false}},
      {"dlerror", {0, false}},
      {"dlopen", {2, false}},
      {"dlsym", {2, false}},
      {"dup", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"dup2",
       {2, false, false, 1, {ValueType::I32, ValueType::I32},
        ValueType::I32}},
      {"dup3",
       {3, false, false, 1,
        {ValueType::I32, ValueType::I32, ValueType::I32}, ValueType::I32}},
      {"endutxent", {0, false}},
      {"epoll_create", {1, false}},
      {"epoll_create1", {1, false}},
      {"epoll_ctl", {4, false}},
      {"epoll_pwait", {5, false}},
      {"epoll_wait", {4, false}},
      {"execv", {2, false}},
      {"execvp", {2, false}},
      {"eventfd", {2, false}},
      {"event_add", {2, false}},
      {"event_base_free", {1, false}},
      {"event_base_loop", {2, false}},
      {"event_base_loopexit", {2, false}},
      {"event_base_new_with_config", {1, false}},
      {"event_base_set", {2, false}},
      {"event_config_free", {1, false}},
      {"event_config_new", {0, false}},
      {"event_config_set_flag", {2, false}},
      {"event_del", {1, false}},
      {"event_get_version", {0, false}},
      {"event_initialized", {1, false}},
      {"event_once", {5, false}},
      {"event_set", {5, false}},
      {"exit", {1, false, true}},
      {"exp", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"fclose", {1, false, false, 1, {}, ValueType::I32}},
      {"fcntl",
       {2, true, false, 1, {ValueType::I32, ValueType::I32},
        ValueType::I32, 3}},
      {"fcntl64",
       {2, true, false, 1, {ValueType::I32, ValueType::I32},
        ValueType::I32, 3}},
      {"fdatasync", {1, false}},
      {"fdopen", {2, false}},
      {"fflush", {1, false}},
      {"fgets", {3, false}},
      {"fgetc", {1, false, false, 1, {}, ValueType::I32}},
      {"fileno", {1, false}},
      {"fopen", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"fopen64", {2, false}},
      {"fprintf", {2, true, false, 1, {}, ValueType::I32}},
      {"fputc", {2, false, false, 1, {}, ValueType::I32}},
      {"fputs", {2, false}},
      {"fread", {4, false}},
      {"free", {1, false, false, 0}},
      {"freeaddrinfo", {1, false}},
      {"freeifaddrs", {1, false}},
      // FFmpeg 公共分配/释放与帧/格式/缓冲池 API，以及 libva 的 vaMapBuffer。
      // 这些导入符号在目标里大量出现；缺失原型时参数个数按 ABI 证据推断、
      // 返回类型按调用点观察推断，容易把个别伪浮点观察扩散到全部调用点。
      {"av_freep", {1, false, false, 0}},
      {"av_frame_free", {1, false, false, 0}},
      {"av_calloc",
       {2, false, false, 1, {}, ValueType::PointerSized}},
      {"av_mallocz",
       {1, false, false, 1, {}, ValueType::PointerSized}},
      {"av_frame_alloc",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"av_pix_fmt_desc_get",
       {1, false, false, 1, {}, ValueType::PointerSized}},
      {"av_buffer_pool_get",
       {1, false, false, 1, {}, ValueType::PointerSized}},
      {"av_buffer_pool_init",
       {2, false, false, 1, {}, ValueType::PointerSized}},
      {"vaMapBuffer", {3, false, false, 1, {}, ValueType::I32}},
      {"fchmod", {2, false}},
      {"fchown", {3, false}},
      {"fscanf", {2, true}},
      {"fseek", {3, false}},
      {"fstat", {2, false}},
      {"fstatfs64", {2, false}},
      {"fstat64", {2, false}},
      {"ftruncate", {2, false}},
      {"ftruncate64", {2, false}},
      {"fork", {0, false, false, 1, {}, ValueType::I32}},
      {"fsync", {1, false}},
      {"ftell", {1, false}},
      {"futimens", {2, false}},
      {"fwrite", {4, false}},
      {"gai_strerror", {1, false}},
      {"getaddrinfo", {4, false}},
      {"getdelim", {4, false}},
      {"getnameinfo", {7, false}},
      {"getcwd", {2, false}},
      {"getegid", {0, false}},
      {"getentropy", {2, false}},
      {"getenv", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"geteuid", {0, false}},
      {"getgid", {0, false}},
      {"getifaddrs", {1, false}},
      {"getgrgid", {1, false}},
      {"getgrgid_r", {5, false}},
      {"getgrnam", {1, false}},
      {"gethostname", {2, false}},
      {"getopt", {3, false}},
      {"getopt_long", {5, false}},
      {"getservbyname", {2, false}},
      {"gethostbyname", {1, false}},
      {"getloadavg", {2, false}},
      {"getpagesize", {0, false}},
      {"getpeername", {3, false}},
      {"getpid", {0, false, false, 1, {}, ValueType::I64}},
      {"getpgrp", {0, false}},
      {"getppid", {0, false}},
      {"getpriority", {2, false}},
      {"getpwnam", {1, false}},
      {"getpwuid", {1, false}},
      {"getpwuid_r", {5, false}},
      {"getrlimit", {2, false}},
      {"getrlimit64", {2, false}},
      {"getrusage", {2, false}},
      {"getsockname", {3, false}},
      {"getsockopt", {5, false}},
      {"getsubopt", {3, false}},
      {"getuid", {0, false}},
      {"gettimeofday", {2, false}},
      {"getxattr", {4, false}},
      {"getc", {1, false, false, 1, {}, ValueType::I32}},
      {"gmtime", {1, false}},
      {"gmtime_r", {2, false}},
      {"gnu_get_libc_version", {0, false}},
      {"glob64", {4, false}},
      {"globfree64", {1, false}},
      {"if_nametoindex", {1, false}},
      {"if_indextoname", {2, false}},
      {"inet_aton", {2, false}},
      {"inet_ntoa", {1, false}},
      {"inet_ntop", {4, false}},
      {"inet_pton", {3, false}},
      {"initgroups", {2, false}},
      {"inotify_add_watch", {3, false}},
      {"inotify_init1", {1, false}},
      {"inotify_rm_watch", {2, false}},
      {"ioctl", {2, true, false, 1, {}, std::nullopt, 3}},
      {"isatty", {1, false}},
      {"iswcntrl", {1, false, false, 1, {}, ValueType::I32}},
      {"iswprint", {1, false, false, 1, {}, ValueType::I32}},
      {"kill", {2, false}},
      {"lchown", {3, false}},
      {"link", {2, false}},
      {"listen", {2, false}},
      {"localtime", {1, false}},
      {"localtime_r", {2, false}},
      {"log", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"lstat", {2, false}},
      {"lstat64", {2, false}},
      {"lseek", {3, false}},
      {"lseek64", {3, false}},
      {"malloc", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"malloc_usable_size", {1, false}},
      {"madvise", {3, false}},
      {"mbrtoc32", {4, false, false, 1, {}, ValueType::I64}},
      {"mbsinit", {1, false, false, 1, {}, ValueType::I32}},
      {"memcmp", {3, false}},
      {"memcpy", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"memchr",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::I8,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"memmove", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"mempcpy", {3, false}},
      {"memset",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::I8,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"mkdir", {2, false}},
      {"mkdtemp", {1, false}},
      {"mkostemp64",
       {2, false, false, 1,
        {ValueType::PointerSized, ValueType::I32}, ValueType::I32}},
      {"mkstemp64", {1, false}},
      {"mlockall", {1, false}},
      {"mmap", {6, false}},
      {"mmap64", {6, false}},
      {"mktime", {1, false}},
      {"mprotect", {3, false}},
      {"msync", {3, false}},
      {"munmap", {2, false}},
      {"nanosleep", {2, false}},
      {"nettle_arcfour_crypt", {4, false}},
      {"nettle_arcfour_set_key", {3, false}},
      {"nettle_knuth_lfib_get", {1, false}},
      {"nettle_knuth_lfib_init", {2, false}},
      {"nettle_sha256_digest", {3, false}},
      {"nettle_sha256_init", {1, false}},
      {"nettle_sha256_update", {3, false}},
      {"nettle_yarrow256_init", {3, false}},
      {"nl_langinfo", {1, false}},
      {"open",
       {2, true, false, 1,
        {ValueType::PointerSized, ValueType::I32}, ValueType::I32, 3}},
      {"open64",
       {2, true, false, 1,
        {ValueType::PointerSized, ValueType::I32}, ValueType::I32, 3}},
      {"openlog", {3, false}},
      {"opendir", {1, false}},
      {"pathconf", {2, false}},
      {"pcre2_code_free_8", {1, false}},
      {"pcre2_get_error_message_8", {3, false}},
      {"pcre2_get_ovector_pointer_8", {1, false}},
      {"pcre2_jit_compile_8", {2, false}},
      {"pcre2_match_data_create_8", {2, false}},
      {"pcre2_match_data_create_from_pattern_8", {2, false}},
      {"pcre2_match_data_free_8", {1, false}},
      {"pcre2_pattern_info_8", {3, false}},
      {"perror", {1, false, false, 0}},
      {"pipe", {1, false}},
      {"pipe2", {2, false}},
      {"posix_fadvise", {4, false, false, 1, {}, ValueType::I32}},
      {"posix_fadvise64", {4, false, false, 1, {}, ValueType::I32}},
      {"posix_fallocate", {3, false, false, 1, {}, ValueType::I32}},
      {"posix_fallocate64", {3, false, false, 1, {}, ValueType::I32}},
      {"posix_memalign", {3, false}},
      {"posix_spawn_file_actions_destroy", {1, false}},
      {"posix_spawn_file_actions_addclosefrom_np", {2, false}},
      {"posix_spawn_file_actions_adddup2", {3, false}},
      {"posix_spawn_file_actions_addfchdir_np", {2, false}},
      {"posix_spawn_file_actions_init", {1, false}},
      {"posix_spawnattr_destroy", {1, false}},
      {"posix_spawnattr_init", {1, false}},
      {"posix_spawnattr_setflags", {2, false}},
      {"posix_spawnattr_setsigdefault", {2, false}},
      {"posix_spawnattr_setsigmask", {2, false}},
      {"poll", {3, false}},
      {"pow",
       {0,
        false,
        false,
        1,
        {ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"printf", {1, true, false, 1, {}, ValueType::I32}},
      {"prctl", {1, true, false, 1, {}, std::nullopt, 3}},
      {"popen", {2, false}},
      {"pread64", {4, false}},
      {"pread", {4, false}},
      {"preadv64", {4, false}},
      {"preadv", {4, false}},
      {"preadv64v2", {5, false}},
      {"av_packet_free", {1, false}},
      {"pwrite", {4, false}},
      {"pwrite64", {4, false}},
      {"pwritev64", {4, false}},
      {"pthread_attr_destroy", {1, false}},
      {"pthread_attr_init", {1, false}},
      {"pthread_attr_setstacksize", {2, false}},
      {"pthread_barrier_destroy", {1, false}},
      {"pthread_barrier_init", {3, false}},
      {"pthread_barrier_wait", {1, false}},
      {"pthread_cond_signal", {1, false}},
      {"pthread_cond_broadcast", {1, false}},
      {"pthread_cond_destroy", {1, false}},
      {"pthread_cond_init", {2, false}},
      {"pthread_cond_timedwait", {3, false}},
      {"pthread_cond_wait", {2, false}},
      {"pthread_condattr_destroy", {1, false}},
      {"pthread_condattr_init", {1, false}},
      {"pthread_condattr_setclock", {2, false}},
      {"pthread_create", {4, false}},
      {"pthread_getaffinity_np", {3, false}},
      {"pthread_getschedparam", {3, false}},
      {"pthread_getspecific", {1, false}},
      {"pthread_join", {2, false}},
      {"pthread_key_create", {2, false}},
      {"pthread_key_delete", {1, false}},
      {"pthread_mutex_destroy", {1, false}},
      {"pthread_mutex_init", {2, false}},
      {"pthread_mutex_lock", {1, false}},
      {"pthread_mutex_trylock", {1, false}},
      {"pthread_mutex_unlock", {1, false}},
      {"pthread_mutexattr_destroy", {1, false}},
      {"pthread_mutexattr_init", {1, false}},
      {"pthread_mutexattr_settype", {2, false}},
      {"pthread_once", {2, false}},
      {"pthread_rwlock_destroy", {1, false}},
      {"pthread_rwlock_init", {2, false}},
      {"pthread_rwlock_rdlock", {1, false}},
      {"pthread_rwlock_tryrdlock", {1, false}},
      {"pthread_rwlock_trywrlock", {1, false}},
      {"pthread_rwlock_unlock", {1, false}},
      {"pthread_rwlock_wrlock", {1, false}},
      {"pthread_self", {0, false}},
      {"pthread_setaffinity_np", {3, false}},
      {"pthread_setschedparam", {3, false}},
      {"pthread_setname_np", {2, false}},
      {"pthread_setspecific", {2, false}},
      {"pthread_sigmask", {3, false}},
      {"putc", {2, false, false, 1, {}, ValueType::I32}},
      {"putchar", {1, false}},
      {"putenv", {1, false}},
      {"puts", {1, false}},
      {"pututxline", {1, false}},
      {"qsort", {4, false, false, 0}},
      {"raise", {1, false}},
      {"rand", {0, false}},
      {"random", {0, false, false, 1, {}, ValueType::I64}},
      {"read", {3, false}},
      {"readv", {3, false}},
      {"readdir", {1, false}},
      {"readdir64", {1, false}},
      {"readlink", {3, false}},
      {"re_comp", {1, false}},
      {"re_exec", {1, false}},
      {"realloc", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"realpath", {2, false}},
      {"recvmmsg", {5, false}},
      {"recv", {4, false}},
      {"recvfrom", {6, false}},
      {"recvmsg", {3, false}},
      {"rename", {2, false}},
      {"rmdir", {1, false}},
      {"sched_get_priority_max", {1, false}},
      {"sched_get_priority_min", {1, false}},
      {"sched_getaffinity", {3, false}},
      {"sched_getcpu", {0, false}},
      {"sched_yield", {0, false}},
      {"sasl_dispose", {1, false}},
      {"sasl_server_init", {2, false}},
      {"sasl_server_start", {6, false}},
      {"sasl_server_step", {5, false}},
      {"scandir64", {4, false}},
      {"select", {5, false}},
      {"sem_destroy", {1, false}},
      {"sem_init", {3, false}},
      {"sem_post", {1, false}},
      {"sem_trywait", {1, false}},
      {"sem_wait", {1, false}},
      {"send", {4, false}},
      {"sendfile", {4, false}},
      {"sendfile64", {4, false}},
      {"sendmmsg", {4, false}},
      {"sendmsg", {3, false}},
      {"av_strerror", {3, false}},
      {"SSL_accept", {1, false}},
      {"SSL_clear", {1, false}},
      {"SSL_connect", {1, false}},
      {"SSL_CTX_check_private_key", {1, false}},
      {"SSL_CTX_ctrl", {4, false}},
      {"SSL_CTX_load_verify_locations", {3, false}},
      {"SSL_CTX_new", {1, false}},
      {"SSL_CTX_sess_set_new_cb", {2, false}},
      {"SSL_CTX_set_cipher_list", {2, false}},
      {"SSL_CTX_set_ciphersuites", {2, false}},
      {"SSL_CTX_set_client_CA_list", {2, false}},
      {"SSL_CTX_set_default_verify_paths", {1, false}},
      {"SSL_CTX_set_options", {2, false}},
      {"SSL_CTX_set_session_id_context", {3, false}},
      {"SSL_CTX_set_verify", {3, false}},
      {"SSL_CTX_set_verify_depth", {2, false}},
      {"SSL_CTX_use_certificate_chain_file", {2, false}},
      {"SSL_CTX_use_PrivateKey_file", {3, false}},
      {"SSL_CTX_free", {1, false}},
      {"RSA_set0_key", {4, false}},
      {"setenv", {3, false}},
      {"setgid", {1, false}},
      {"setgroups", {2, false}},
      {"setlocale", {2, false}},
      {"setpriority", {3, false}},
      {"setregid", {2, false}},
      {"setreuid", {2, false}},
      {"setrlimit", {2, false}},
      {"setrlimit64", {2, false}},
      {"setbuf", {2, false}},
      {"setvbuf", {4, false}},
      {"setsid", {0, false}},
      {"setsockopt", {5, false}},
      {"setuid", {1, false}},
      {"setutxent", {0, false}},
      {"shutdown", {2, false}},
      {"sigaction", {3, false}},
      {"sigaddset", {2, false}},
      {"sigdelset", {2, false}},
      {"sigemptyset", {1, false}},
      {"sigfillset", {1, false}},
      {"sigismember", {2, false, false, 1, {}, ValueType::I32}},
      {"__sysv_signal", {2, false}},
      {"signal", {2, false}},
      {"sigprocmask", {3, false}},
      {"sin", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"sinf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"sinh", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"sinhf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"snprintf", {3, true}},
      {"av_usleep", {1, false}},
      {"socket", {3, false}},
      {"socketpair", {4, false}},
      {"SSL_free", {1, false}},
      {"SSL_get_error", {2, false}},
      {"SSL_load_client_CA_file", {1, false}},
      {"SSL_new", {1, false}},
      {"SSL_pending", {1, false}},
      {"SSL_read", {3, false}},
      {"SSL_set_connect_state", {1, false}},
      {"SSL_set_fd", {2, false}},
      {"SSL_set_info_callback", {2, false}},
      {"SSL_shutdown", {1, false}},
      {"SSL_write", {3, false}},
      {"sleep", {1, false}},
      {"splice", {6, false}},
      {"sqrtf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"srandom", {1, false}},
      {"srand", {1, false}},
      {"sqrt", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"sqrtl",
       {1,
        false,
        false,
        1,
        {ValueType::LongDouble},
        ValueType::LongDouble}},
      {"sscanf", {2, true}},
      {"sprintf", {2, true, false, 1, {}, ValueType::I32}},
      {"stat", {2, false}},
      {"stat64", {2, false}},
      {"statfs64", {2, false}},
      {"strcasecmp", {2, false, false, 1, {}, ValueType::I32}},
      {"strcat", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"strchr", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"strchrnul", {2, false}},
      {"strcmp", {2, false, false, 1, {}, ValueType::I32}},
      {"strcoll", {2, false, false, 1, {}, ValueType::I32}},
      {"strcpy", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"strcspn", {2, false}},
      {"strdup", {1, false}},
      {"strerror", {1, false}},
      {"strerror_r", {3, false}},
      {"strftime", {4, false}},
      {"strlen", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"strlcat", {3, false}},
      {"strlcpy", {3, false}},
      {"strncasecmp", {3, false, false, 1, {}, ValueType::I32}},
      {"strndup", {2, false}},
      {"strnlen", {2, false}},
      {"strncmp", {3, false, false, 1, {}, ValueType::I32}},
      {"strncpy", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"strrchr", {2, false}},
      {"strsep", {2, false}},
      {"strstr", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"getline", {3, false}},
      {"strtok", {2, false}},
      {"strtok_r", {3, false}},
      {"strtod",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::Double}},
      {"strtof",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::Float}},
      {"strtol", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"strtold",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::LongDouble}},
      {"strtoll", {3, false}},
      {"strtoul", {3, false}},
      {"strtoull", {3, false}},
      {"syscall", {1, true}},
      {"sysinfo", {1, false}},
      {"sysconf", {1, false}},
      {"symlink", {2, false}},
      {"tan", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"tanf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"tanh", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"tanhf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"tcgetattr", {2, false}},
      {"tcsetattr", {3, false}},
      {"tgamma", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"time", {1, false}},
      {"timegm", {1, false}},
      {"TLS_client_method", {0, false}},
      {"TLS_server_method", {0, false}},
      {"trunc", {0, false, false, 1, {ValueType::Double}, ValueType::Double}},
      {"truncf", {0, false, false, 1, {ValueType::Float}, ValueType::Float}},
      {"ttyname_r", {3, false}},
      {"tzset", {0, false}},
      {"umask", {1, false}},
      {"uname", {1, false}},
      {"unlink", {1, false}},
      {"unsetenv", {1, false}},
      {"updwtmpx", {2, false}},
      {"utime", {2, false}},
      {"utimensat", {4, false}},
      {"usleep", {1, false}},
      {"wait", {1, false}},
      {"waitpid", {3, false}},
      {"wcrtomb", {3, false, false}},
      {"write", {3, false}},
      {"writev", {3, false}},
      {"bindtextdomain", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"dgettext", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"dngettext", {4, false, false, 1, {}, ValueType::PointerSized}},
      {"err", {1, true, true, 0}},
      {"errx", {1, true, true, 0}},
      {"error", {3, true, false, 1}},
      {"error_at_line", {5, true, false, 1}},
      {"fnmatch", {3, false, false, 1, {}, ValueType::I32}},
      {"fstatat", {4, false, false, 1, {}, ValueType::I32}},
      {"getrandom", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"gettext", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"iconv", {5, false, false, 1, {}, ValueType::PointerSized}},
      {"iconv_close", {1, false, false, 1, {}, ValueType::I32}},
      {"iconv_open", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"mbrtowc", {4, false, false, 1, {}, ValueType::PointerSized}},
      {"ngettext", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"openat",
       {3, true, false, 1,
        {ValueType::I32, ValueType::PointerSized, ValueType::I32},
        ValueType::I32, 4}},
      {"readlinkat", {4, false, false, 1, {}, ValueType::PointerSized}},
      {"regcomp", {3, false, false, 1, {}, ValueType::I32}},
      {"regexec", {5, false, false, 1, {}, ValueType::I32}},
      {"regfree", {1, false, false, 0}},
      {"renameat", {4, false, false, 1, {}, ValueType::I32}},
      {"textdomain", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"unlinkat", {3, false, false, 1, {}, ValueType::I32}},
      {"verr", {3, false, true, 0}},
      {"verrx", {3, false, true, 0}},
      {"verror", {4, false, false, 0}},
      {"verror_at_line", {6, false, false, 0}},
      {"vwarn", {2, false, false, 0}},
      {"vwarnx", {2, false, false, 0}},
      {"warn", {1, true, false, 0}},
      {"warnx", {1, true, false, 0}},
      {"wcwidth", {1, false, false, 1, {}, ValueType::I32}},
      {"rewind", {1, false, false, 0}},
      {"clearerr", {1, false, false, 0}},
      {"flockfile", {1, false, false, 0}},
      {"funlockfile", {1, false, false, 0}},
      // POSIX/glibc batch2 (logs/20261213-05)：标准原型缺失时未知外部
      // 函数按 0 参处理，会静默丢掉全部实参（如 copy_file_range 的 6 参、
      // aligned_alloc 的 2 参）；签名按系统头文件核对，TypedReturn 只钉
      // 返回寄存器数/类型，参数类型仍按 ABI 证据槽推断（与 fgets/fread
      // 等既有无 TypedParams 条目一致）。
      {"aligned_alloc", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"bcmp", {3, false, false, 1, {}, ValueType::I32}},
      {"clearerr_unlocked", {1, false, false, 0}},
      {"copy_file_range",
       {6, false, false, 1, {}, ValueType::PointerSized}},
      {"fchdir", {1, false, false, 1, {}, ValueType::I32}},
      {"fdopendir", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"feof", {1, false, false, 1, {}, ValueType::I32}},
      {"feof_unlocked", {1, false, false, 1, {}, ValueType::I32}},
      {"ferror", {1, false, false, 1, {}, ValueType::I32}},
      {"ferror_unlocked", {1, false, false, 1, {}, ValueType::I32}},
      {"fflush_unlocked", {1, false, false, 1, {}, ValueType::I32}},
      {"fread_unlocked",
       {4, false, false, 1, {}, ValueType::PointerSized}},
      {"fwrite_unlocked",
       {4, false, false, 1, {}, ValueType::PointerSized}},
      {"getc_unlocked", {1, false, false, 1, {}, ValueType::I32}},
      {"linkat", {5, false, false, 1, {}, ValueType::I32}},
      {"mkfifo", {2, false, false, 1, {}, ValueType::I32}},
      {"mknod", {3, false, false, 1, {}, ValueType::I32}},
      {"mkostemp",
       {2, false, false, 1,
        {ValueType::PointerSized, ValueType::I32}, ValueType::I32}},
      {"mkstemp", {1, false, false, 1, {}, ValueType::I32}},
      {"putchar_unlocked", {1, false, false, 1, {}, ValueType::I32}},
      {"reallocarray", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"symlinkat", {3, false, false, 1, {}, ValueType::I32}},
      {"tolower", {1, false, false, 1, {}, ValueType::I32}},
      {"toupper", {1, false, false, 1, {}, ValueType::I32}},
      // MSVC UCRT startup/stdio/runtime 与 Win32 Kernel32 常见导入函数。
      // UCRT 的 __stdio_common_* 是普通非变参函数（va_list 是显式指针参数），
      // 按真实 Windows SDK 签名建模，不能当成 vararg。
      {"__acrt_iob_func",
       {1, false, false, 1, {ValueType::I32}, ValueType::PointerSized}},
      {"__current_exception",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__current_exception_context",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__p___argc", {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__p___argv", {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__p__commode", {0, false, false, 1, {}, ValueType::PointerSized}},
      {"__setusermatherr",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"__std_type_info_destroy_list",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"__stdio_common_vfprintf",
       {5,
        false,
        false,
        1,
        {ValueType::I64,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::I32}},
      {"__stdio_common_vsnprintf_s",
       {7,
        false,
        false,
        1,
        {ValueType::I64,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::I32}},
      {"__stdio_common_vsprintf",
       {6,
        false,
        false,
        1,
        {ValueType::I64,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::I32}},
      {"_c_exit", {0, false, false, 0}},
      {"_cexit", {0, false, false, 0}},
      {"_configthreadlocale",
       {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"_configure_narrow_argv",
       {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"_crt_atexit",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::I32}},
      {"_get_initial_narrow_environment",
       {0, false, false, 1, {}, ValueType::PointerSized}},
      {"_initialize_narrow_environment",
       {0, false, false, 1, {}, ValueType::I32}},
      {"_initialize_onexit_table",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::I32}},
      {"_initterm",
       {2,
        false,
        false,
        0,
        {ValueType::PointerSized, ValueType::PointerSized}}},
      {"_initterm_e",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::I32}},
      {"_register_onexit_function",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::I32}},
      {"_register_thread_local_exe_atexit_callback",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"_seh_filter_exe",
       {2,
        false,
        false,
        1,
        {ValueType::I32, ValueType::PointerSized},
        ValueType::I32}},
      {"_set_app_type", {1, false, false, 0, {ValueType::I32}}},
      {"_set_fmode",
       {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"_set_new_mode",
       {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"terminate", {0, false, true, 0}},
      // Win32 Kernel32.
      {"GetCurrentProcessId",
       {0, false, false, 1, {}, ValueType::I32}},
      {"GetCurrentThreadId",
       {0, false, false, 1, {}, ValueType::I32}},
      {"GetModuleHandleW",
       {1,
        false,
        false,
        1,
        {ValueType::PointerSized},
        ValueType::PointerSized}},
      {"GetStartupInfoW",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"GetSystemTimeAsFileTime",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"InitializeSListHead",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"IsDebuggerPresent",
       {0, false, false, 1, {}, ValueType::I32}},
      {"IsProcessorFeaturePresent",
       {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"QueryPerformanceCounter",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::I32}},
      {"RtlCaptureContext",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"RtlLookupFunctionEntry",
       {3,
        false,
        false,
        1,
        {ValueType::I64, ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"RtlVirtualUnwind",
       {8,
        false,
        false,
        1,
        {ValueType::I32,
         ValueType::I64,
         ValueType::I64,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"SetUnhandledExceptionFilter",
       {1,
        false,
        false,
        1,
        {ValueType::PointerSized},
        ValueType::PointerSized}},
      {"UnhandledExceptionFilter",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::I32}},
      // ISO C99 <wctype.h> / <ctype.h> / <wchar.h>、<math.h>、POSIX 及
      // Itanium C++ ABI 标准外部原型。缺失时 unknown external 会按 0 参/
      // 变参处理，把未使用的 ABI 输入寄存器（如 RSI）拉成残余寄存器读，
      // 或漏掉 ldexp/frexp/modf 的整数/指针实参槽。以下条目均按标准头
      // 文件签名核对；TypedParams 非空时 FixedArgs 沿用既有表口径，只
      // 计非 Float/Double 参数个数。
      // <wctype.h>
      {"iswalnum", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswalpha", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswblank", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswdigit", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswgraph", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswlower", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswpunct", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswspace", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswupper", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iswxdigit", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"towlower", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"towupper", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"wctype",
       {1, false, false, 1, {ValueType::PointerSized},
        ValueType::PointerSized}},
      {"iswctype",
       {2,
        false,
        false,
        1,
        {ValueType::I32, ValueType::PointerSized},
        ValueType::I32}},
      {"wctrans",
       {1, false, false, 1, {ValueType::PointerSized},
        ValueType::PointerSized}},
      {"towctrans",
       {2,
        false,
        false,
        1,
        {ValueType::I32, ValueType::PointerSized},
        ValueType::I32}},
      // <ctype.h>
      {"isalnum", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isalpha", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isblank", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"iscntrl", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isdigit", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isgraph", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"islower", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isprint", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"ispunct", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isspace", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isupper", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"isxdigit", {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      // <wchar.h>
      {"wcslen",
       {1, false, false, 1, {ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wcschr",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::I32},
        ValueType::PointerSized}},
      {"wcsrchr",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::I32},
        ValueType::PointerSized}},
      {"wcscmp",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::I32}},
      {"wcsncmp",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::I32}},
      {"wcscpy",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wcsncpy",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wcscat",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wcsncat",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wmemchr",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::I32,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wmemcmp",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::I32}},
      {"wmemcpy",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wmemmove",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wmemset",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::I32,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wcswidth",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::I32}},
      {"mblen",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::I32}},
      {"mbstowcs",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"wcstombs",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      // <math.h>
      {"ldexp",
       {1,
        false,
        false,
        1,
        {ValueType::Double, ValueType::I32},
        ValueType::Double}},
      {"ldexpf",
       {1,
        false,
        false,
        1,
        {ValueType::Float, ValueType::I32},
        ValueType::Float}},
      {"scalbn",
       {1,
        false,
        false,
        1,
        {ValueType::Double, ValueType::I32},
        ValueType::Double}},
      {"scalbnf",
       {1,
        false,
        false,
        1,
        {ValueType::Float, ValueType::I32},
        ValueType::Float}},
      {"frexp",
       {1,
        false,
        false,
        1,
        {ValueType::Double, ValueType::PointerSized},
        ValueType::Double}},
      {"frexpf",
       {1,
        false,
        false,
        1,
        {ValueType::Float, ValueType::PointerSized},
        ValueType::Float}},
      {"modf",
       {1,
        false,
        false,
        1,
        {ValueType::Double, ValueType::PointerSized},
        ValueType::Double}},
      {"modff",
       {1,
        false,
        false,
        1,
        {ValueType::Float, ValueType::PointerSized},
        ValueType::Float}},
      {"fma",
       {0,
        false,
        false,
        1,
        {ValueType::Double, ValueType::Double, ValueType::Double},
        ValueType::Double}},
      {"fmaf",
       {0,
        false,
        false,
        1,
        {ValueType::Float, ValueType::Float, ValueType::Float},
        ValueType::Float}},
      {"sincos",
       {2,
        false,
        false,
        0,
        {ValueType::Double, ValueType::PointerSized,
         ValueType::PointerSized}}},
      {"sincosf",
       {2,
        false,
        false,
        0,
        {ValueType::Float, ValueType::PointerSized,
         ValueType::PointerSized}}},
      // <string.h> / <stdio.h> / POSIX / Itanium C++ ABI
      {"strncat",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"strpbrk",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"strspn",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::PointerSized}},
      {"memrchr",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::I8,
         ValueType::PointerSized},
        ValueType::PointerSized}},
      {"ungetc",
       {2,
        false,
        false,
        1,
        {ValueType::I32, ValueType::PointerSized},
        ValueType::I32}},
      {"fseeko",
       {3,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized, ValueType::I32},
        ValueType::I32}},
      {"fseeko64", {3, false}},
      {"ftello",
       {1, false, false, 1, {ValueType::PointerSized},
        ValueType::PointerSized}},
      {"ftello64", {1, false}},
      {"sigaltstack",
       {2,
        false,
        false,
        1,
        {ValueType::PointerSized, ValueType::PointerSized},
        ValueType::I32}},
      {"strsignal",
       {1, false, false, 1, {ValueType::I32}, ValueType::PointerSized}},
      {"tcgetpgrp",
       {1, false, false, 1, {ValueType::I32}, ValueType::I32}},
      {"if_freenameindex",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"__cxa_guard_acquire",
       {1, false, false, 1, {ValueType::PointerSized}, ValueType::I32}},
      {"__cxa_guard_release",
       {1, false, false, 0, {ValueType::PointerSized}}},
      {"__cxa_guard_abort",
       {1, false, false, 0, {ValueType::PointerSized}}},
    };
  return prototypes;
}

const NativeExternalPrototype *
lookupNativeExternalPrototype(const NativeExternalPrototypeMap &prototypes,
                              llvm::StringRef name) {
  auto it = prototypes.find(name);
  return it == prototypes.end() ? nullptr : &it->second;
}

std::string mapLegacyX86ReturnRegisterForAbi(
    llvm::StringRef registerName,
    const std::vector<std::string> &integerOutputRegisters) {
  std::optional<unsigned> index;
  if (registerName == "RAX" || registerName == "EAX" ||
      registerName == "AX" || registerName == "AL") {
    index = 0;
  } else if (registerName == "RDX" || registerName == "EDX" ||
             registerName == "DX" || registerName == "DL") {
    index = 1;
  }
  if (!index || *index >= integerOutputRegisters.size()) {
    return registerName.str();
  }
  return integerOutputRegisters[*index];
}

std::optional<NativeExternalPrototypeMap>
loadNativeExternalPrototypesJson(llvm::StringRef path,
                                 std::string &errorMessage) {
  return loadPrototypeJsonFile(path, defaultNativeExternalPrototypes(),
                               errorMessage);
}

std::optional<NativeExternalPrototypeMap>
loadNativeExternalPrototypesFileJson(llvm::StringRef path,
                                     std::string &errorMessage) {
  return loadPrototypeJsonFile(path, NativeExternalPrototypeMap{},
                               errorMessage);
}

bool parseNativeExternalPrototypesObject(
    const llvm::json::Object &object,
    NativeExternalPrototypeMap &prototypes,
    std::string &errorMessage) {
  return loadPrototypeMap(object, prototypes, errorMessage);
}

} // namespace notdec::bin2llvm
