#include "notdec-bin2llvm/core/NativePipelineSpec.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/JSON.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/raw_ostream.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <limits>
#include <string>
#include <system_error>
#include <utility>

namespace notdec::bin2llvm {
namespace {

namespace fs = std::filesystem;
using llvm::StringRef;
using llvm::json::Array;
using llvm::json::Object;
using llvm::json::Value;

bool fail(std::string &Error, const llvm::Twine &Path,
          const llvm::Twine &Message) {
  Error = (Path + ": " + Message).str();
  return false;
}

std::string joinPath(StringRef Prefix, StringRef Key) {
  if (Prefix.empty()) {
    return Key.str();
  }
  return (Prefix + "." + Key).str();
}

bool checkKeys(const Object &Obj, llvm::ArrayRef<StringRef> Allowed,
               StringRef Path, std::string &Error) {
  for (const auto &Entry : Obj) {
    StringRef Key = Entry.first;
    if (llvm::find(Allowed, Key) == Allowed.end()) {
      return fail(Error, Path,
                  "unknown key '" + Key + "' (allowed: " +
                      llvm::join(Allowed, ", ") + ")");
    }
  }
  return true;
}

bool readBool(const Object &Obj, StringRef Key, bool &Out, StringRef Path,
              std::string &Error) {
  const Value *V = Obj.get(Key);
  if (V == nullptr) {
    return true;
  }
  std::optional<bool> Parsed = V->getAsBoolean();
  if (!Parsed) {
    return fail(Error, joinPath(Path, Key), "expected bool");
  }
  Out = *Parsed;
  return true;
}

bool readUnsigned(const Object &Obj, StringRef Key, unsigned &Out,
                  StringRef Path, std::string &Error) {
  const Value *V = Obj.get(Key);
  if (V == nullptr) {
    return true;
  }
  std::optional<int64_t> Parsed = V->getAsInteger();
  if (!Parsed || *Parsed < 0) {
    return fail(Error, joinPath(Path, Key), "expected non-negative integer");
  }
  if (*Parsed > static_cast<int64_t>(std::numeric_limits<unsigned>::max())) {
    return fail(Error, joinPath(Path, Key),
                "expected unsigned 32-bit integer");
  }
  Out = static_cast<unsigned>(*Parsed);
  return true;
}

bool readOptionalUnsigned(const Object &Obj, StringRef Key,
                          std::optional<unsigned> &Out, StringRef Path,
                          std::string &Error) {
  const Value *V = Obj.get(Key);
  if (V == nullptr) {
    return true;
  }
  std::optional<int64_t> Parsed = V->getAsInteger();
  if (!Parsed || *Parsed < 0) {
    return fail(Error, joinPath(Path, Key), "expected non-negative integer");
  }
  if (*Parsed > static_cast<int64_t>(std::numeric_limits<unsigned>::max())) {
    return fail(Error, joinPath(Path, Key),
                "expected unsigned 32-bit integer");
  }
  Out = static_cast<unsigned>(*Parsed);
  return true;
}

bool readString(const Object &Obj, StringRef Key, std::string &Out,
                StringRef Path, std::string &Error) {
  const Value *V = Obj.get(Key);
  if (V == nullptr) {
    return true;
  }
  std::optional<StringRef> Parsed = V->getAsString();
  if (!Parsed) {
    return fail(Error, joinPath(Path, Key), "expected string");
  }
  Out = Parsed->str();
  return true;
}

bool readStringArray(const Object &Obj, StringRef Key,
                     std::vector<std::string> &Out, StringRef Path,
                     std::string &Error) {
  const Value *V = Obj.get(Key);
  if (V == nullptr) {
    return true;
  }
  const Array *Items = V->getAsArray();
  if (Items == nullptr) {
    return fail(Error, joinPath(Path, Key), "expected array of strings");
  }
  Out.clear();
  for (size_t I = 0; I < Items->size(); ++I) {
    std::optional<StringRef> Item = (*Items)[I].getAsString();
    if (!Item) {
      return fail(Error, joinPath(Path, Key) + "[" + llvm::Twine(I) + "]",
                  "expected string");
    }
    Out.push_back(Item->str());
  }
  return true;
}

bool parseUint64Text(StringRef Text, uint64_t &Out) {
  if (Text.empty()) {
    return false;
  }
  std::string Buffer = Text.str();
  size_t End = 0;
  unsigned long long Parsed = 0;
  try {
    Parsed = std::stoull(Buffer, &End, 0);
  } catch (const std::exception &) {
    return false;
  }
  if (End != Buffer.size()) {
    return false;
  }
  Out = static_cast<uint64_t>(Parsed);
  return true;
}

// --- 选择器 ----------------------------------------------------------------

bool parseSelector(const Value &V, StringRef Path, NativeFunctionSelector &Out,
                   std::string &Error) {
  const Object *Obj = V.getAsObject();
  if (Obj == nullptr) {
    return fail(Error, Path, "expected object");
  }
  if (!checkKeys(*Obj, {"name", "glob", "symbol", "address", "optional"},
                 Path, Error)) {
    return false;
  }
  std::string Name;
  std::string Glob;
  std::string Symbol;
  if (!readString(*Obj, "name", Name, Path, Error) ||
      !readString(*Obj, "glob", Glob, Path, Error) ||
      !readString(*Obj, "symbol", Symbol, Path, Error) ||
      !readBool(*Obj, "optional", Out.Optional, Path, Error)) {
    return false;
  }
  if (!Name.empty()) {
    Out.Name = std::move(Name);
  }
  if (!Glob.empty()) {
    Out.Glob = std::move(Glob);
  }
  if (!Symbol.empty()) {
    Out.Symbol = std::move(Symbol);
  }
  if (const Value *Addr = Obj->get("address")) {
    if (std::optional<StringRef> Text = Addr->getAsString()) {
      uint64_t Parsed = 0;
      if (!parseUint64Text(*Text, Parsed)) {
        return fail(Error, joinPath(Path, "address"),
                    "expected integer or numeric string");
      }
      Out.Address = Parsed;
    } else if (std::optional<int64_t> Parsed = Addr->getAsInteger()) {
      if (*Parsed < 0) {
        return fail(Error, joinPath(Path, "address"),
                    "expected non-negative address");
      }
      Out.Address = static_cast<uint64_t>(*Parsed);
    } else {
      return fail(Error, joinPath(Path, "address"),
                  "expected integer or numeric string");
    }
  }
  if (Out.empty()) {
    return fail(Error, Path, "select needs at least one of name/glob/symbol/address");
  }
  return true;
}

bool parseSelectors(const Array &Items, StringRef Path,
                    std::vector<NativeFunctionSelector> &Out,
                    std::string &Error) {
  Out.clear();
  for (size_t I = 0; I < Items.size(); ++I) {
    NativeFunctionSelector Selector;
    std::string ItemPath =
        (Path + "[" + llvm::Twine(I) + "]").str();
    if (!parseSelector(Items[I], ItemPath, Selector, Error)) {
      return false;
    }
    Out.push_back(std::move(Selector));
  }
  return true;
}

bool readSelectors(const Object &Obj, StringRef Key,
                   std::vector<NativeFunctionSelector> &Out, StringRef Path,
                   std::string &Error) {
  const Value *V = Obj.get(Key);
  if (V == nullptr) {
    return true;
  }
  const Array *Items = V->getAsArray();
  if (Items == nullptr) {
    return fail(Error, joinPath(Path, Key), "expected array of selectors");
  }
  return parseSelectors(*Items, joinPath(Path, Key), Out, Error);
}

// --- 属性 ------------------------------------------------------------------

// `params`/`returns` 的数组元素：字符串 "RAX" 或对象 {"register":"RAX",
// "width":64}。宽度缺省时后面按寄存器名/整宽推断。
std::string uppercaseRegisterName(StringRef Name) {
  std::string Result = Name.str();
  for (char &Character : Result) {
    if (Character >= 'a' && Character <= 'z') {
      Character = static_cast<char>(Character - 'a' + 'A');
    }
  }
  return Result;
}

// 把规范寄存器名与常见子寄存器归一到同一族，用于 returns/preserves 冲突
// 校验。约定名统一大写后比较，至少严格拦截同名与 x86/AArch64 子寄存器。
std::string registerConflictFamilyKey(StringRef Register) {
  std::string Upper = uppercaseRegisterName(Register);
  auto inFamilies = [&](llvm::ArrayRef<StringRef> Names) {
    return llvm::find(Names, Upper) != Names.end();
  };
  static const StringRef RaxFamily[] = {"RAX", "EAX", "AX", "AL", "AH"};
  static const StringRef RbxFamily[] = {"RBX", "EBX", "BX", "BL", "BH"};
  static const StringRef RcxFamily[] = {"RCX", "ECX", "CX", "CL", "CH"};
  static const StringRef RdxFamily[] = {"RDX", "EDX", "DX", "DL", "DH"};
  static const StringRef RsiFamily[] = {"RSI", "ESI", "SI", "SIL"};
  static const StringRef RdiFamily[] = {"RDI", "EDI", "DI", "DIL"};
  static const StringRef RbpFamily[] = {"RBP", "EBP", "BP", "BPL"};
  static const StringRef RspFamily[] = {"RSP", "ESP", "SP", "SPL"};
  if (inFamilies(RaxFamily)) {
    return "RAX";
  }
  if (inFamilies(RbxFamily)) {
    return "RBX";
  }
  if (inFamilies(RcxFamily)) {
    return "RCX";
  }
  if (inFamilies(RdxFamily)) {
    return "RDX";
  }
  if (inFamilies(RsiFamily)) {
    return "RSI";
  }
  if (inFamilies(RdiFamily)) {
    return "RDI";
  }
  if (inFamilies(RbpFamily)) {
    return "RBP";
  }
  if (inFamilies(RspFamily)) {
    return "RSP";
  }
  auto digitsAfter = [&](StringRef Prefix, std::string &Digits) {
    if (!StringRef(Upper).starts_with(Prefix)) {
      return false;
    }
    StringRef Rest = StringRef(Upper).drop_front(Prefix.size());
    if (Rest.empty()) {
      return false;
    }
    for (char Character : Rest) {
      if (Character < '0' || Character > '9') {
        return false;
      }
    }
    Digits = Rest.str();
    return true;
  };
  std::string Digits;
  if (digitsAfter("R", Digits)) {
    return "R" + Digits;
  }
  for (StringRef Suffix : {StringRef("D"), StringRef("W"), StringRef("B")}) {
    if (Upper.size() > 2 && Upper[0] == 'R' && Upper.back() == Suffix[0]) {
      std::string Base = Upper.substr(0, Upper.size() - 1);
      unsigned Index = 0;
      if (digitsAfter(Base, Digits)) {
        if (StringRef(Digits).getAsInteger(10, Index)) {
          continue;
        }
      }
      if (Index >= 8 && Index <= 15) {
        return Base;
      }
    }
  }
  for (StringRef Prefix : {StringRef("XMM"), StringRef("YMM"),
                           StringRef("ZMM")}) {
    if (digitsAfter(Prefix, Digits)) {
      return "ZMM" + Digits;
    }
  }
  // AArch64 向量寄存器窄视图 q/d/s/h/b/v 与 z 归一化到同一 z 族。
  for (StringRef Prefix : {StringRef("Z"), StringRef("Q"), StringRef("D"),
                           StringRef("S"), StringRef("H"), StringRef("B"),
                           StringRef("V")}) {
    if (digitsAfter(Prefix, Digits)) {
      return "Z" + Digits;
    }
  }
  if (Upper.size() > 1 && (Upper[0] == 'X' || Upper[0] == 'W')) {
    StringRef Rest = StringRef(Upper).drop_front(1);
    bool AllDigits = !Rest.empty();
    for (char Character : Rest) {
      if (Character < '0' || Character > '9') {
        AllDigits = false;
        break;
      }
    }
    if (AllDigits) {
      return "X" + Rest.str();
    }
  }
  return Upper;
}

bool checkPreservesRegisterConflicts(
    const std::optional<std::vector<NativeRegisterSlotSpec>> &Returns,
    const std::optional<std::vector<NativeRegisterSlotSpec>> &Preserves,
    StringRef PreservesPath, std::string &Error) {
  if (!Returns || !Preserves) {
    return true;
  }
  for (const NativeRegisterSlotSpec &Preserved : *Preserves) {
    std::string PreservedKey = registerConflictFamilyKey(Preserved.Register);
    for (const NativeRegisterSlotSpec &Returned : *Returns) {
      if (PreservedKey == registerConflictFamilyKey(Returned.Register)) {
        return fail(Error, PreservesPath,
                    "conflicts with returns on register '" +
                        Preserved.Register + "'");
      }
    }
  }
  return true;
}

bool validatePreservesRegisterSlots(
    const std::vector<NativeRegisterSlotSpec> &Slots, StringRef Path,
    std::string &Error) {
  for (const NativeRegisterSlotSpec &Spec : Slots) {
    if (isForbiddenPreservesRegisterName(Spec.Register)) {
      return fail(Error, Path,
                  "forbidden register '" + Spec.Register +
                      "' (preserves cannot declare stack pointer, flags, or "
                      "TLS registers)");
    }
  }
  return true;
}

bool parseRegisterSlotArray(const Object &Bag, StringRef Key,
                            std::vector<NativeRegisterSlotSpec> &Out,
                            StringRef Path, std::string &Error) {
  const Array *Items = Bag.getArray(Key);
  if (Items == nullptr) {
    if (Bag.get(Key) != nullptr) {
      Error = (Path + ": expected array").str();
      return false;
    }
    return true;
  }
  for (size_t I = 0; I < Items->size(); ++I) {
    std::string ItemPath = (Path + "[" + std::to_string(I) + "]").str();
    NativeRegisterSlotSpec Spec;
    const Value &Item = (*Items)[I];
    if (std::optional<StringRef> Text = Item.getAsString()) {
      Spec.Register = Text->str();
    } else if (const Object *Slot = Item.getAsObject()) {
      if (!checkKeys(*Slot, {"register", "width"}, ItemPath, Error)) {
        return false;
      }
      if (!readString(*Slot, "register", Spec.Register, ItemPath, Error)) {
        return false;
      }
      if (const Value *Width = Slot->get("width")) {
        std::optional<int64_t> Number = Width->getAsInteger();
        if (!Number || *Number <= 0) {
          Error = ItemPath + ".width: expected positive integer";
          return false;
        }
        Spec.Width = static_cast<unsigned>(*Number);
      }
    } else {
      Error = ItemPath + ": expected string or object";
      return false;
    }
    if (Spec.Register.empty()) {
      Error = ItemPath + ": needs a non-empty register name";
      return false;
    }
    Out.push_back(std::move(Spec));
  }
  return true;
}

bool parseAttributes(const Value &V, StringRef Path,
                     NativeFunctionAttributes &Out, std::string &Error) {
  const Object *Obj = V.getAsObject();
  if (Obj == nullptr) {
    return fail(Error, Path, "expected object");
  }
  if (!checkKeys(*Obj,
                 {"noreturn", "nounwind", "willreturn", "noinline",
                  "alwaysinline", "cold", "memory"},
                 Path, Error)) {
    return false;
  }
  // readBool 只在 key 存在时写值；这里需要区分"没写"和"写了 false"。
  auto readOptionalBool = [&](StringRef Key,
                              std::optional<bool> &Slot) -> bool {
    const Value *Item = Obj->get(Key);
    if (Item == nullptr) {
      return true;
    }
    std::optional<bool> Parsed = Item->getAsBoolean();
    if (!Parsed) {
      return fail(Error, joinPath(Path, Key), "expected bool");
    }
    Slot = *Parsed;
    return true;
  };
  Out = NativeFunctionAttributes{};
  if (!readOptionalBool("noreturn", Out.NoReturn) ||
      !readOptionalBool("nounwind", Out.NoUnwind) ||
      !readOptionalBool("willreturn", Out.WillReturn) ||
      !readOptionalBool("noinline", Out.NoInline) ||
      !readOptionalBool("alwaysinline", Out.AlwaysInline) ||
      !readOptionalBool("cold", Out.Cold)) {
    return false;
  }
  if (const Value *Memory = Obj->get("memory")) {
    std::optional<StringRef> Text = Memory->getAsString();
    if (!Text) {
      return fail(Error, joinPath(Path, "memory"), "expected string");
    }
    std::string Value = Text->str();
    if (Value != "none" && Value != "read" && Value != "write" &&
        Value != "readwrite" && Value != "argmem" &&
        Value != "inaccessiblemem") {
      return fail(Error, joinPath(Path, "memory"),
                  "expected one of none/read/write/readwrite/argmem/"
                  "inaccessiblemem");
    }
    Out.Memory = std::move(Value);
  }
  if (Out.empty()) {
    return fail(Error, Path, "attributes object is empty");
  }
  return true;
}

// --- 调用点语义覆盖 --------------------------------------------------------

bool parseCallsiteHint(const Value &V, StringRef Path, NativeCallsiteHint &Out,
                       std::string &Error) {
  const Object *Item = V.getAsObject();
  if (Item == nullptr) {
    return fail(Error, Path, "expected object");
  }
  if (!checkKeys(*Item,
                 {"caller", "callee", "block", "indirect", "occurrence",
                  "func_occurrence", "vararg_int_args", "vararg_float_args",
                  "stack_arg_bytes", "params", "returns", "preserves",
                  "noreturn"},
                 Path, Error)) {
    return false;
  }
  if (!readString(*Item, "caller", Out.Caller, Path, Error) ||
      !readString(*Item, "callee", Out.Callee, Path, Error) ||
      !readString(*Item, "block", Out.Block, Path, Error) ||
      !readBool(*Item, "indirect", Out.Indirect, Path, Error) ||
      !readUnsigned(*Item, "occurrence", Out.Occurrence, Path, Error) ||
      !readOptionalUnsigned(*Item, "func_occurrence", Out.FuncOccurrence, Path,
                            Error) ||
      !readOptionalUnsigned(*Item, "vararg_int_args", Out.VarArgIntArgs, Path,
                            Error) ||
      !readOptionalUnsigned(*Item, "vararg_float_args", Out.VarArgFloatArgs,
                            Path, Error)) {
    return false;
  }
  if (Out.Caller.empty()) {
    return fail(Error, joinPath(Path, "caller"), "needs a non-empty caller");
  }
  if (Out.Callee.empty() && !Out.Indirect) {
    return fail(Error, Path, "needs callee or indirect=true");
  }
  if (const Value *StackArgBytes = Item->get("stack_arg_bytes")) {
    std::optional<int64_t> Parsed = StackArgBytes->getAsInteger();
    if (!Parsed || *Parsed < 0) {
      return fail(Error, joinPath(Path, "stack_arg_bytes"),
                  "expected non-negative integer");
    }
    if (*Parsed % 8 != 0) {
      return fail(Error, joinPath(Path, "stack_arg_bytes"),
                  "expected a multiple of 8");
    }
    Out.StackArgBytes = static_cast<uint64_t>(*Parsed);
  }
  if (Item->get("params") != nullptr) {
    std::vector<NativeRegisterSlotSpec> Slots;
    if (!parseRegisterSlotArray(*Item, "params", Slots,
                                joinPath(Path, "params"), Error)) {
      return false;
    }
    Out.Params = std::move(Slots);
  }
  if (Item->get("returns") != nullptr) {
    std::vector<NativeRegisterSlotSpec> Slots;
    if (!parseRegisterSlotArray(*Item, "returns", Slots,
                                joinPath(Path, "returns"), Error)) {
      return false;
    }
    Out.Returns = std::move(Slots);
  }
  if (Item->get("preserves") != nullptr) {
    std::vector<NativeRegisterSlotSpec> Slots;
    std::string PreservesPath = joinPath(Path, "preserves");
    if (!parseRegisterSlotArray(*Item, "preserves", Slots, PreservesPath,
                                Error) ||
        !validatePreservesRegisterSlots(Slots, PreservesPath, Error) ||
        !checkPreservesRegisterConflicts(Out.Returns, Slots, PreservesPath,
                                         Error)) {
      return false;
    }
    Out.Preserves = std::move(Slots);
  }
  if (const Value *NoReturn = Item->get("noreturn")) {
    std::optional<bool> Parsed = NoReturn->getAsBoolean();
    if (!Parsed) {
      return fail(Error, joinPath(Path, "noreturn"), "expected bool");
    }
    Out.NoReturn = *Parsed;
  }
  return true;
}

bool parseCallsites(const Value &V, StringRef Path,
                    std::vector<NativeCallsiteHint> &Out, std::string &Error) {
  const Array *Items = V.getAsArray();
  if (Items == nullptr) {
    return fail(Error, Path, "expected array");
  }
  for (size_t I = 0; I < Items->size(); ++I) {
    NativeCallsiteHint Hint;
    std::string ItemPath =
        (Path + "[" + llvm::Twine(I) + "]").str();
    if (!parseCallsiteHint((*Items)[I], ItemPath, Hint, Error)) {
      return false;
    }
    Out.push_back(std::move(Hint));
  }
  return true;
}

// --- 路径解析 --------------------------------------------------------------

std::string normalizePath(const fs::path &Path) {
  std::string Result = Path.lexically_normal().string();
  while (Result.size() > 1 &&
         Result.back() == static_cast<char>(fs::path::preferred_separator)) {
    Result.pop_back();
  }
  return Result;
}

std::string resolveAgainstRoot(const std::string &Root,
                               const std::string &Path) {
  fs::path Candidate(Path);
  if (Candidate.is_absolute()) {
    return normalizePath(Candidate);
  }
  return normalizePath(fs::path(Root) / Candidate);
}

bool hashFile(const std::string &Path, std::string &Sha256,
              std::string &Error) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> Buffer =
      llvm::MemoryBuffer::getFile(Path);
  if (!Buffer) {
    Error = "failed to read " + Path + ": " + Buffer.getError().message();
    return false;
  }
  llvm::SHA256 Hash;
  Hash.update((*Buffer)->getBuffer());
  std::array<uint8_t, 32> Digest = Hash.final();
  Sha256 = llvm::toHex(Digest, /*LowerCase=*/true);
  return true;
}

bool resolveExternalPrototypesPath(const std::string &RawPath,
                                   const std::string &RootPath,
                                   StringRef OptionsPath,
                                   std::string &ResolvedPath,
                                   std::string &Sha256, std::string &Error) {
  ResolvedPath = resolveAgainstRoot(RootPath, RawPath);
  if (!fs::exists(ResolvedPath)) {
    return fail(Error, OptionsPath,
                "file not found: " + ResolvedPath);
  }
  if (!hashFile(ResolvedPath, Sha256, Error)) {
    Error = OptionsPath.str() + ": " + Error;
    return false;
  }
  return true;
}

// 按 key 覆写合并原型映射（后加载者覆盖先加载者）。
void mergeExternalPrototypeMap(NativeExternalPrototypeMap &Out,
                               NativeExternalPrototypeMap &In) {
  for (auto &Entry : In) {
    Out[Entry.first] = std::move(Entry.second);
  }
}

bool loadResolvedExternalPrototypesFile(
    const std::string &ResolvedPath, StringRef ErrorPrefix,
    NativeExternalPrototypeMap &Out,
    std::vector<std::pair<std::string, std::string>> *LoadedFiles,
    std::string &Error) {
  std::string PrototypeError;
  std::optional<NativeExternalPrototypeMap> Loaded =
      loadNativeExternalPrototypesFileJson(ResolvedPath, PrototypeError);
  if (!Loaded) {
    Error = (ErrorPrefix + ": " + PrototypeError).str();
    return false;
  }
  std::string Sha256;
  std::string HashError;
  if (!hashFile(ResolvedPath, Sha256, HashError)) {
    Error = (ErrorPrefix + ": " + HashError).str();
    return false;
  }
  if (LoadedFiles != nullptr) {
    LoadedFiles->emplace_back(ResolvedPath, Sha256);
  }
  // 只合并文件显式声明的条目并按 key 覆写：既不会把未提及的内置符号带进
  // InlineExternalPrototypes，也能让后加载文件把内置符号显式改回默认值。
  mergeExternalPrototypeMap(Out, *Loaded);
  return true;
}

bool loadExternalPrototypesValue(
    const Value &Val, StringRef BaseDir, StringRef ErrorPrefix,
    NativeExternalPrototypeMap &Out,
    std::vector<std::pair<std::string, std::string>> *LoadedFiles,
    std::string &Error) {
  if (const Object *ExternalObject = Val.getAsObject()) {
    NativeExternalPrototypeMap Parsed;
    std::string PrototypeError;
    if (!parseNativeExternalPrototypesObject(*ExternalObject, Parsed,
                                             PrototypeError)) {
      Error = (ErrorPrefix + ": " + PrototypeError).str();
      return false;
    }
    mergeExternalPrototypeMap(Out, Parsed);
    return true;
  }
  if (std::optional<StringRef> PathString = Val.getAsString()) {
    if (PathString->empty()) {
      Error = (ErrorPrefix + ": expected non-empty string path").str();
      return false;
    }
    std::string Base =
        BaseDir.empty()
            ? std::string(".")
            : normalizePath(fs::absolute(fs::path(BaseDir.str())));
    std::string ResolvedPath =
        resolveAgainstRoot(Base, PathString->str());
    return loadResolvedExternalPrototypesFile(
        ResolvedPath, ErrorPrefix, Out, LoadedFiles, Error);
  }
  if (const Array *Items = Val.getAsArray()) {
    for (size_t I = 0; I < Items->size(); ++I) {
      const Value &Element = (*Items)[I];
      std::string ElementPrefix =
          (ErrorPrefix + "[" + llvm::Twine(I) + "]").str();
      if (Element.getAsObject() == nullptr &&
          !Element.getAsString().has_value()) {
        Error = ElementPrefix + ": expected object or string path";
        return false;
      }
      if (!loadExternalPrototypesValue(Element, BaseDir, ElementPrefix, Out,
                                       LoadedFiles, Error)) {
        return false;
      }
    }
    return true;
  }
  Error = (ErrorPrefix + ": expected object, string path, or array").str();
  return false;
}

// --- 各 stage 的 options ----------------------------------------------------

bool parseInstCombineOptions(const Object &Options, StringRef Path,
                             NativeStageConfig &Stage, std::string &Error) {
  if (!checkKeys(Options, {"early_cse", "bdce", "exclude"}, Path, Error)) {
    return false;
  }
  if (!readBool(Options, "early_cse", Stage.InstCombine.EarlyCSE, Path,
                Error) ||
      !readBool(Options, "bdce", Stage.InstCombine.Bdce, Path, Error)) {
    return false;
  }
  return readSelectors(Options, "exclude", Stage.InstCombine.Exclude, Path,
                       Error);
}

bool parseStackFrameRewriteOptions(const Object &Options, StringRef Path,
                                   NativeStageConfig &Stage,
                                   std::string &Error) {
  if (!checkKeys(Options, {"rewrite_pads", "unknown_external_callee"}, Path,
                 Error)) {
    return false;
  }
  NativeStackFrameRewriteConfig &Frame = Stage.StackFrameRewrite;
  return readBool(Options, "rewrite_pads", Frame.RewritePads, Path, Error) &&
         readBool(Options, "unknown_external_callee",
                  Frame.UnknownExternalCallee, Path, Error);
}

bool parseLocalRegisterSSAOptions(const Object &Options, StringRef Path,
                                  NativeStageConfig &Stage,
                                  std::string &Error) {
  if (!checkKeys(Options,
                 {"print_summary", "sound", "standard_simplification",
                  "use_live_out_facts", "enable_vararg_recovery",
                  "external_prototypes", "ignored_registers"},
                 Path, Error)) {
    return false;
  }
  NativeLocalRegisterSSAConfig &Local = Stage.LocalRegisterSSA;
  return readBool(Options, "print_summary", Local.PrintSummary, Path, Error) &&
         readBool(Options, "sound", Local.Sound, Path, Error) &&
         readBool(Options, "standard_simplification",
                  Local.StandardSimplification, Path, Error) &&
         readBool(Options, "use_live_out_facts", Local.UseLiveOutFacts, Path,
                  Error) &&
         readBool(Options, "enable_vararg_recovery",
                  Local.EnableVarArgRecovery, Path, Error) &&
         readString(Options, "external_prototypes", Local.ExternalPrototypes,
                    Path, Error) &&
         readStringArray(Options, "ignored_registers", Local.IgnoredRegisters,
                         Path, Error);
}

bool parseRegisterDemandOptions(const Object &Options, StringRef Path,
                                NativeStageConfig &Stage, std::string &Error) {
  if (!checkKeys(Options,
                 {"print_summary", "sound", "external_prototypes",
                  "ignored_registers"},
                 Path, Error)) {
    return false;
  }
  NativeRegisterDemandConfig &Demand = Stage.RegisterDemand;
  return readBool(Options, "print_summary", Demand.PrintSummary, Path, Error) &&
         readBool(Options, "sound", Demand.Sound, Path, Error) &&
         readString(Options, "external_prototypes", Demand.ExternalPrototypes,
                    Path, Error) &&
         readStringArray(Options, "ignored_registers", Demand.IgnoredRegisters,
                         Path, Error);
}

bool parseRegisterInterfaceRewriteOptions(const Object &Options,
                                          StringRef Path,
                                          NativeStageConfig &Stage,
                                          std::string &Error) {
  if (!checkKeys(Options,
                 {"print_summary", "sound", "dry_run", "external_prototypes",
                  "ignored_registers"},
                 Path, Error)) {
    return false;
  }
  NativeRegisterInterfaceRewriteConfig &Rewrite =
      Stage.RegisterInterfaceRewrite;
  return readBool(Options, "print_summary", Rewrite.PrintSummary, Path,
                  Error) &&
         readBool(Options, "sound", Rewrite.Sound, Path, Error) &&
         readBool(Options, "dry_run", Rewrite.DryRun, Path, Error) &&
         readString(Options, "external_prototypes",
                    Rewrite.ExternalPrototypesJsonPath, Path, Error) &&
         readStringArray(Options, "ignored_registers", Rewrite.IgnoredRegisters,
                         Path, Error);
}

bool parseIROverrideOptions(const Object &Options, StringRef Path,
                            NativeStageConfig &Stage, std::string &Error) {
  if (!checkKeys(Options,
                 {"file", "select", "entry", "allow_undefined", "strip_debug",
                  "attributes_from"},
                 Path, Error)) {
    return false;
  }
  NativeIROverrideOptions &Override = Stage.IROverride;
  if (!readString(Options, "file", Override.File, Path, Error)) {
    return false;
  }
  if (Override.File.empty()) {
    return fail(Error, joinPath(Path, "file"), "missing required key");
  }
  if (!readSelectors(Options, "select", Override.Select, Path, Error) ||
      !readString(Options, "entry", Override.Entry, Path, Error) ||
      !readBool(Options, "allow_undefined", Override.AllowUndefined, Path,
                Error) ||
      !readBool(Options, "strip_debug", Override.StripDebug, Path, Error)) {
    return false;
  }
  std::string AttributesFrom = "target";
  if (!readString(Options, "attributes_from", AttributesFrom, Path, Error)) {
    return false;
  }
  if (AttributesFrom != "target" && AttributesFrom != "override") {
    return fail(Error, joinPath(Path, "attributes_from"),
                "expected target or override");
  }
  Override.AttributesFromOverride = AttributesFrom == "override";
  return true;
}

bool parseFinalCleanupOptions(const Object &Options, StringRef Path,
                              NativeStageConfig &Stage, std::string &Error) {
  if (!checkKeys(Options, {"global_dce", "preserve_address_taken"}, Path,
                 Error)) {
    return false;
  }
  NativeFinalCleanupOptions &Cleanup = Stage.FinalCleanup;
  if (const Value *GlobalDce = Options.get("global_dce")) {
    if (std::optional<bool> AsBool = GlobalDce->getAsBoolean()) {
      Cleanup.GlobalDce = *AsBool
                              ? NativeFinalCleanupOptions::GlobalDceMode::Enabled
                              : NativeFinalCleanupOptions::GlobalDceMode::Disabled;
    } else if (std::optional<StringRef> AsString = GlobalDce->getAsString()) {
      if (*AsString != "auto") {
        return fail(Error, joinPath(Path, "global_dce"),
                    "expected \"auto\", true or false");
      }
      Cleanup.GlobalDce = NativeFinalCleanupOptions::GlobalDceMode::Auto;
    } else {
      return fail(Error, joinPath(Path, "global_dce"),
                  "expected \"auto\", true or false");
    }
  }
  return readBool(Options, "preserve_address_taken",
                  Cleanup.PreserveAddressTaken, Path, Error);
}

bool parseRodataMaterializeOptions(const Object &Options, StringRef Path,
                                    NativeStageConfig &Stage,
                                    std::string &Error) {
  if (!checkKeys(Options,
                 {"enable", "materialize_strings", "materialize_direct_data",
                  "materialize_vtables"},
                 Path, Error)) {
    return false;
  }
  NativeRodataMaterializeConfig &Rodata = Stage.RodataMaterialize;
  return readBool(Options, "enable", Rodata.Enable, Path, Error) &&
         readBool(Options, "materialize_strings", Rodata.MaterializeStrings,
                  Path, Error) &&
         readBool(Options, "materialize_direct_data",
                  Rodata.MaterializeDirectData, Path, Error) &&
         readBool(Options, "materialize_vtables", Rodata.MaterializeVTables,
                  Path, Error);
}

bool parseJumpTableSwitchIndexOptions(const Object &Options, StringRef Path,
                                      NativeStageConfig &Stage,
                                      std::string &Error) {
  if (!checkKeys(Options, {"enable"}, Path, Error)) {
    return false;
  }
  return readBool(Options, "enable",
                  Stage.JumpTableSwitchIndex.Enable, Path, Error);
}

bool parseNoOptions(const Object &Options, StringRef Path,
                    NativeStageConfig &Stage, std::string &Error) {
  (void)Stage;
  return checkKeys(Options, llvm::ArrayRef<StringRef>(), Path, Error);
}

// `functions[]` 的单个元素。`name` 是 `select: {name: ...}` 的简洁别名。
bool parseFunctionConfig(const Object &Item, StringRef Path,
                         NativeFunctionConfig &Function, std::string &Error) {
  if (!checkKeys(Item, {"select", "name", "pin", "attributes", "abi",
                        "signature", "preserves"},
                 Path, Error)) {
    return false;
  }
  const Value *Select = Item.get("select");
  const Value *Name = Item.get("name");
  if (Select != nullptr && Name != nullptr) {
    return fail(Error, Path, "name cannot be combined with select");
  }
  if (Select != nullptr) {
    if (!parseSelector(*Select, joinPath(Path, "select"), Function.Select,
                       Error)) {
      return false;
    }
  } else if (Name != nullptr) {
    std::optional<StringRef> Text = Name->getAsString();
    if (!Text || Text->empty()) {
      return fail(Error, joinPath(Path, "name"),
                  "expected non-empty string");
    }
    Function.Select.Name = Text->str();
  } else {
    return fail(Error, joinPath(Path, "select"),
                "missing required key (select or name)");
  }
  if (!readBool(Item, "pin", Function.Pin, Path, Error)) {
    return false;
  }
  if (const Value *Attributes = Item.get("attributes")) {
    if (!parseAttributes(*Attributes, joinPath(Path, "attributes"),
                         Function.Attributes, Error)) {
      return false;
    }
  }
  if (const Value *Abi = Item.get("abi")) {
    std::optional<StringRef> Text = Abi->getAsString();
    if (!Text) {
      return fail(Error, joinPath(Path, "abi"), "expected string");
    }
    if (*Text == "external") {
      Function.AbiConvention = NativeFunctionConfig::Abi::External;
    } else if (*Text == "internal") {
      Function.AbiConvention = NativeFunctionConfig::Abi::Internal;
    } else {
      return fail(Error, joinPath(Path, "abi"),
                  "expected \"external\" or \"internal\"");
    }
  }
  if (const Value *Signature = Item.get("signature")) {
    const Object *SignatureObject = Signature->getAsObject();
    if (SignatureObject == nullptr) {
      return fail(Error, joinPath(Path, "signature"), "expected object");
    }
    if (!checkKeys(*SignatureObject, {"params", "returns"},
                   joinPath(Path, "signature"), Error)) {
      return false;
    }
    const bool HasParams = SignatureObject->get("params") != nullptr;
    const bool HasReturns = SignatureObject->get("returns") != nullptr;
    if (!HasParams && !HasReturns) {
      return fail(Error, joinPath(Path, "signature"),
                  "signature needs at least one of params/returns");
    }
    NativeSignaturePin Pin;
    if (HasParams) {
      std::vector<NativeRegisterSlotSpec> Params;
      if (!parseRegisterSlotArray(
              *SignatureObject, "params", Params,
              joinPath(joinPath(Path, "signature"), "params"), Error)) {
        return false;
      }
      Pin.Params = std::move(Params);
    }
    if (HasReturns) {
      std::vector<NativeRegisterSlotSpec> Returns;
      if (!parseRegisterSlotArray(
              *SignatureObject, "returns", Returns,
              joinPath(joinPath(Path, "signature"), "returns"), Error)) {
        return false;
      }
      Pin.Returns = std::move(Returns);
    }
    Function.Signature = std::move(Pin);
  }
  if (Item.get("preserves") != nullptr) {
    std::vector<NativeRegisterSlotSpec> Slots;
    std::string PreservesPath = joinPath(Path, "preserves");
    std::optional<std::vector<NativeRegisterSlotSpec>> SignatureReturns;
    if (Function.Signature.has_value() &&
        Function.Signature->Returns.has_value()) {
      SignatureReturns = *Function.Signature->Returns;
    }
    if (!parseRegisterSlotArray(Item, "preserves", Slots, PreservesPath,
                                Error) ||
        !validatePreservesRegisterSlots(Slots, PreservesPath, Error) ||
        !checkPreservesRegisterConflicts(
            SignatureReturns, Slots, PreservesPath, Error)) {
      return false;
    }
    Function.Preserves = std::move(Slots);
  }
  if (!Function.Pin && Function.Attributes.empty() &&
      Function.AbiConvention == NativeFunctionConfig::Abi::Unset &&
      !Function.Signature.has_value() && !Function.Preserves.has_value()) {
    return fail(Error, Path,
                "needs at least one of pin/attributes/abi/signature/preserves");
  }
  return true;
}

bool parseFunctionArray(const Value &V, StringRef Path,
                        std::vector<NativeFunctionConfig> &Out,
                        std::string &Error) {
  const Array *Items = V.getAsArray();
  if (Items == nullptr) {
    return fail(Error, Path, "expected array");
  }
  for (size_t I = 0; I < Items->size(); ++I) {
    const Object *Item = (*Items)[I].getAsObject();
    std::string ItemPath =
        (Path + "[" + llvm::Twine(I) + "]").str();
    if (Item == nullptr) {
      return fail(Error, ItemPath, "expected object");
    }
    NativeFunctionConfig Function;
    if (!parseFunctionConfig(*Item, ItemPath, Function, Error)) {
      return false;
    }
    Out.push_back(std::move(Function));
  }
  return true;
}

const NativeStageDescriptor StageDescriptors[] = {
    {"instcombine", NativeStageKind::InstCombine, /*Repeatable=*/true,
     /*Filterable=*/true, &parseInstCombineOptions},
    {"stack-frame-rewrite", NativeStageKind::StackFrameRewrite,
     /*Repeatable=*/false, /*Filterable=*/false,
     &parseStackFrameRewriteOptions},
    {"local-register-ssa", NativeStageKind::LocalRegisterSSA,
     /*Repeatable=*/false, /*Filterable=*/false,
     &parseLocalRegisterSSAOptions},
    {"register-demand-analysis", NativeStageKind::RegisterDemandAnalysis,
     /*Repeatable=*/false, /*Filterable=*/false, &parseRegisterDemandOptions},
    {"register-interface-rewrite",
     NativeStageKind::RegisterInterfaceRewrite, /*Repeatable=*/false,
     /*Filterable=*/false, &parseRegisterInterfaceRewriteOptions},
    {"function-pointer-promotion", NativeStageKind::FunctionPointerPromotion,
     /*Repeatable=*/false, /*Filterable=*/false, &parseNoOptions},
    {"post-rewrite-peephole", NativeStageKind::PostRewritePeephole,
     /*Repeatable=*/false, /*Filterable=*/false, &parseNoOptions},
    {"ir-override", NativeStageKind::IROverride, /*Repeatable=*/true,
     /*Filterable=*/false, &parseIROverrideOptions},
    {"jumptable-switch-index", NativeStageKind::JumpTableSwitchIndex,
     /*Repeatable=*/false, /*Filterable=*/false,
     &parseJumpTableSwitchIndexOptions},
    {"rodata-materialize", NativeStageKind::RodataMaterialize,
     /*Repeatable=*/false, /*Filterable=*/false,
     &parseRodataMaterializeOptions},
    {"final-cleanup", NativeStageKind::FinalCleanup, /*Repeatable=*/false,
     /*Filterable=*/false, &parseFinalCleanupOptions},
    {"erase-dead-helpers", NativeStageKind::EraseDeadHelpers,
     /*Repeatable=*/true, /*Filterable=*/false, &parseNoOptions},
};

} // namespace

llvm::ArrayRef<NativeStageDescriptor> nativeStageDescriptors() {
  return StageDescriptors;
}

const NativeStageDescriptor *findNativeStageDescriptor(StringRef Name) {
  for (const NativeStageDescriptor &Descriptor : StageDescriptors) {
    if (Descriptor.Name == Name) {
      return &Descriptor;
    }
  }
  return nullptr;
}

const NativeStageDescriptor *
findNativeStageDescriptor(NativeStageKind Kind) {
  for (const NativeStageDescriptor &Descriptor : StageDescriptors) {
    if (Descriptor.Kind == Kind) {
      return &Descriptor;
    }
  }
  return nullptr;
}

NativeConfig defaultNativeConfig(NativePipelineInput Input) {
  NativeConfig Config;
  auto append = [&Config](StringRef Name) {
    const NativeStageDescriptor *Descriptor = findNativeStageDescriptor(Name);
    if (Descriptor == nullptr) {
      return;
    }
    NativeStageConfig Stage;
    Stage.Kind = Descriptor->Kind;
    Stage.Name = Descriptor->Name.str();
    Config.Pipeline.push_back(std::move(Stage));
  };

  append("instcombine");
  append("stack-frame-rewrite");
  // 三阶段寄存器消除：局部 Range SSA（符号边界）→ 只读跨函数活跃性分析 → 延后接口重建。
  append("local-register-ssa");
  append("register-interface-rewrite");
  append("instcombine");
  if (Input == NativePipelineInput::Binary) {
    append("function-pointer-promotion");
  }
  append("post-rewrite-peephole");
  append("jumptable-switch-index");
  append("rodata-materialize");
  append("final-cleanup");
  // final-cleanup 会把 notdec.reg.insert/extract 展开成 zext/shl/and/or，再
  // 化简 + BDCE 收掉死位生产链。
  append("instcombine");
  append("erase-dead-helpers");

  // 默认序列里只有第一次 InstCombine 不开 EarlyCSE：后续几次都在寄存器
  // 重写之后，需要先折叠重复的 lane 链。final-cleanup 之后那次额外开 BDCE（位级
  // DCE），用来切掉死位生产链。
  bool FirstInstCombine = true;
  bool AfterFinalCleanup = false;
  for (NativeStageConfig &Stage : Config.Pipeline) {
    if (Stage.Kind == NativeStageKind::FinalCleanup) {
      AfterFinalCleanup = true;
      continue;
    }
    if (Stage.Kind != NativeStageKind::InstCombine) {
      continue;
    }
    if (FirstInstCombine) {
      FirstInstCombine = false;
      continue;
    }
    Stage.InstCombine.EarlyCSE = true;
    if (AfterFinalCleanup) {
      Stage.InstCombine.Bdce = true;
      AfterFinalCleanup = false;
    }
  }
  return Config;
}

std::optional<NativeConfig> parseNativeConfig(StringRef Text,
                                              StringRef ConfigPath,
                                              NativePipelineInput Input,
                                              std::string &Error) {
  (void)Input;
  llvm::Expected<Value> Parsed = llvm::json::parse(Text);
  if (!Parsed) {
    Error = llvm::toString(Parsed.takeError());
    return std::nullopt;
  }
  const Object *Root = Parsed->getAsObject();
  if (Root == nullptr) {
    Error = "root: expected object";
    return std::nullopt;
  }
  if (!checkKeys(*Root,
                 {"schema_version", "root", "pipeline", "functions",
                  "external_prototypes", "callsites"},
                 "root", Error)) {
    return std::nullopt;
  }

  std::string AbsoluteConfigPath = normalizePath(fs::absolute(fs::path(ConfigPath.str())));
  fs::path ConfigDir = fs::path(AbsoluteConfigPath).parent_path();
  if (ConfigDir.empty()) {
    ConfigDir = ".";
  }

  NativeConfig Config;
  Config.SourcePath = AbsoluteConfigPath;

  if (const Value *Version = Root->get("schema_version")) {
    std::optional<int64_t> ParsedVersion = Version->getAsInteger();
    if (!ParsedVersion) {
      Error = "schema_version: expected integer";
      return std::nullopt;
    }
    if (*ParsedVersion != 1) {
      Error = ("schema_version: unsupported version " +
               llvm::Twine(*ParsedVersion) + " (expected 1)")
                  .str();
      return std::nullopt;
    }
    Config.SchemaVersion = static_cast<unsigned>(*ParsedVersion);
  } else {
    Error = "schema_version: missing required key";
    return std::nullopt;
  }

  std::string RootText = ".";
  if (!readString(*Root, "root", RootText, "root", Error)) {
    return std::nullopt;
  }
  Config.RootPath =
      normalizePath(fs::absolute(ConfigDir / fs::path(RootText)));

  const Value *Pipeline = Root->get("pipeline");
  if (Pipeline == nullptr) {
    Error = "pipeline: missing required key";
    return std::nullopt;
  }
  const Array *Stages = Pipeline->getAsArray();
  if (Stages == nullptr) {
    Error = "pipeline: expected array";
    return std::nullopt;
  }

  std::vector<NativeStageKind> SeenKinds;
  for (size_t I = 0; I < Stages->size(); ++I) {
    std::string Path = "pipeline[" + std::to_string(I) + "]";
    const Object *StageObject = (*Stages)[I].getAsObject();
    if (StageObject == nullptr) {
      Error = Path + ": expected object";
      return std::nullopt;
    }
    if (!checkKeys(*StageObject, {"stage", "options"}, Path, Error)) {
      return std::nullopt;
    }
    std::string StageName;
    if (!readString(*StageObject, "stage", StageName, Path, Error)) {
      return std::nullopt;
    }
    if (StageName.empty()) {
      Error = Path + ".stage: missing required key";
      return std::nullopt;
    }
    const NativeStageDescriptor *Descriptor =
        findNativeStageDescriptor(StageName);
    if (Descriptor == nullptr) {
      Error = Path + ".stage: unknown stage '" + StageName + "'";
      return std::nullopt;
    }
    if (!Descriptor->Repeatable &&
        llvm::is_contained(SeenKinds, Descriptor->Kind)) {
      Error = Path + ".stage: stage '" + StageName +
              "' is not repeatable and already appears earlier";
      return std::nullopt;
    }
    SeenKinds.push_back(Descriptor->Kind);

    NativeStageConfig Stage;
    Stage.Kind = Descriptor->Kind;
    Stage.Name = Descriptor->Name.str();
    const Value *Options = StageObject->get("options");
    if (Options != nullptr) {
      const Object *OptionsObject = Options->getAsObject();
      if (OptionsObject == nullptr) {
        Error = Path + ".options: expected object";
        return std::nullopt;
      }
      std::string OptionsPath = Path + ".options";
      if (!Descriptor->ParseOptions(*OptionsObject, OptionsPath, Stage,
                                    Error)) {
        return std::nullopt;
      }
    }
    if (Stage.Kind == NativeStageKind::IROverride) {
      NativeIROverrideOptions &Override = Stage.IROverride;
      if (Override.File.empty()) {
        Error = Path + ".options.file: missing required key";
        return std::nullopt;
      }
      Override.ResolvedFile =
          resolveAgainstRoot(Config.RootPath, Override.File);
      if (!fs::exists(Override.ResolvedFile)) {
        Error = Path + ".options.file: file not found: " +
                Override.ResolvedFile;
        return std::nullopt;
      }
      if (!hashFile(Override.ResolvedFile, Override.Sha256, Error)) {
        return std::nullopt;
      }
    }
    switch (Stage.Kind) {
    case NativeStageKind::LocalRegisterSSA: {
      NativeLocalRegisterSSAConfig &Local = Stage.LocalRegisterSSA;
      if (!Local.ExternalPrototypes.empty() &&
          !resolveExternalPrototypesPath(
              Local.ExternalPrototypes, Config.RootPath,
              Path + ".options.external_prototypes",
              Local.ResolvedExternalPrototypes,
              Local.ExternalPrototypesSha256, Error)) {
        return std::nullopt;
      }
      break;
    }
    case NativeStageKind::RegisterDemandAnalysis: {
      NativeRegisterDemandConfig &Demand = Stage.RegisterDemand;
      if (!Demand.ExternalPrototypes.empty() &&
          !resolveExternalPrototypesPath(
              Demand.ExternalPrototypes, Config.RootPath,
              Path + ".options.external_prototypes",
              Demand.ResolvedExternalPrototypes,
              Demand.ExternalPrototypesSha256, Error)) {
        return std::nullopt;
      }
      break;
    }
    case NativeStageKind::RegisterInterfaceRewrite: {
      NativeRegisterInterfaceRewriteConfig &Rewrite =
          Stage.RegisterInterfaceRewrite;
      if (!Rewrite.ExternalPrototypesJsonPath.empty() &&
          !resolveExternalPrototypesPath(
              Rewrite.ExternalPrototypesJsonPath, Config.RootPath,
              Path + ".options.external_prototypes",
              Rewrite.ResolvedExternalPrototypes,
              Rewrite.ExternalPrototypesSha256, Error)) {
        return std::nullopt;
      }
      break;
    }
    default:
      break;
    }
    Config.Pipeline.push_back(std::move(Stage));
  }

  if (const Value *ExternalPrototypes = Root->get("external_prototypes")) {
    NativeExternalPrototypeMap Prototypes;
    if (!loadExternalPrototypesValue(
            *ExternalPrototypes, Config.RootPath, "external_prototypes",
            Prototypes,
            &Config.ExternalPrototypeFiles, Error)) {
      return std::nullopt;
    }
    if (!Config.InlineExternalPrototypes) {
      Config.InlineExternalPrototypes.emplace();
    }
    mergeExternalPrototypeMap(*Config.InlineExternalPrototypes, Prototypes);
  }

  if (const Value *Functions = Root->get("functions")) {
    if (!parseFunctionArray(*Functions, "functions", Config.Functions,
                            Error)) {
      return std::nullopt;
    }
  }

  if (const Value *Callsites = Root->get("callsites")) {
    if (!parseCallsites(*Callsites, "callsites", Config.Callsites, Error)) {
      return std::nullopt;
    }
  }

  return Config;
}

std::optional<NativeConfig> loadNativeConfig(StringRef Path,
                                             NativePipelineInput Input,
                                             std::string &Error) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> Buffer =
      llvm::MemoryBuffer::getFile(Path);
  if (!Buffer) {
    Error = "failed to read config " + Path.str() + ": " +
            Buffer.getError().message();
    return std::nullopt;
  }
  return parseNativeConfig((*Buffer)->getBuffer(), Path, Input, Error);
}

bool loadNativeSemanticHintsIntoConfig(StringRef Path, NativeConfig &Config,
                                       std::string &Error) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> Buffer =
      llvm::MemoryBuffer::getFile(Path);
  if (!Buffer) {
    Error = "failed to read semantic hints " + Path.str() + ": " +
            Buffer.getError().message();
    return false;
  }
  llvm::Expected<Value> Parsed = llvm::json::parse(Buffer.get()->getBuffer());
  if (!Parsed) {
    Error = "failed to parse semantic hints " + Path.str() + ": " +
            llvm::toString(Parsed.takeError());
    return false;
  }
  const Object *Root = Parsed->getAsObject();
  if (Root == nullptr) {
    Error = Path.str() + ": root: expected object";
    return false;
  }
  std::string KeyError;
  if (!checkKeys(*Root, {"external_prototypes", "functions", "callsites"},
                 "root", KeyError)) {
    Error = Path.str() + ": " + KeyError;
    return false;
  }

  std::string AbsoluteHintsPath =
      normalizePath(fs::absolute(fs::path(Path.str())));
  std::string BaseDir =
      normalizePath(fs::path(AbsoluteHintsPath).parent_path());

  bool HasExternalPrototypes = false;
  NativeExternalPrototypeMap ParsedPrototypes;
  std::vector<std::pair<std::string, std::string>> LoadedFiles;
  if (const Value *ExternalPrototypes = Root->get("external_prototypes")) {
    if (!loadExternalPrototypesValue(*ExternalPrototypes, BaseDir,
                                     "external_prototypes", ParsedPrototypes,
                                     &LoadedFiles, Error)) {
      Error = Path.str() + ": " + Error;
      return false;
    }
    HasExternalPrototypes = true;
  }

  std::vector<NativeFunctionConfig> ParsedFunctions;
  if (const Value *Functions = Root->get("functions")) {
    if (!parseFunctionArray(*Functions, "functions", ParsedFunctions, Error)) {
      Error = Path.str() + ": " + Error;
      return false;
    }
  }

  std::vector<NativeCallsiteHint> ParsedCallsites;
  if (const Value *Callsites = Root->get("callsites")) {
    if (!parseCallsites(*Callsites, "callsites", ParsedCallsites, Error)) {
      Error = Path.str() + ": " + Error;
      return false;
    }
  }

  // 整份文件全部校验通过后一次性提交，保证任何一步失败时 Config 保持原样。
  if (HasExternalPrototypes) {
    if (!Config.InlineExternalPrototypes) {
      Config.InlineExternalPrototypes.emplace();
    }
    mergeExternalPrototypeMap(*Config.InlineExternalPrototypes,
                              ParsedPrototypes);
  }
  Config.ExternalPrototypeFiles.insert(
      Config.ExternalPrototypeFiles.end(),
      std::make_move_iterator(LoadedFiles.begin()),
      std::make_move_iterator(LoadedFiles.end()));
  Config.Functions.insert(
      Config.Functions.end(),
      std::make_move_iterator(ParsedFunctions.begin()),
      std::make_move_iterator(ParsedFunctions.end()));
  Config.Callsites.insert(
      Config.Callsites.end(),
      std::make_move_iterator(ParsedCallsites.begin()),
      std::make_move_iterator(ParsedCallsites.end()));
  return true;
}

bool loadNativeExternalPrototypesFileIntoConfig(StringRef Path,
                                                NativeConfig &Config,
                                                std::string &Error) {
  if (Path.empty()) {
    Error = "external_prototypes: expected non-empty string path";
    return false;
  }
  std::string ResolvedPath =
      normalizePath(fs::absolute(fs::path(Path.str())));
  NativeExternalPrototypeMap ParsedPrototypes;
  std::vector<std::pair<std::string, std::string>> LoadedFiles;
  if (!loadResolvedExternalPrototypesFile(
          ResolvedPath, "external_prototypes", ParsedPrototypes,
          &LoadedFiles, Error)) {
    return false;
  }
  if (!Config.InlineExternalPrototypes) {
    Config.InlineExternalPrototypes.emplace();
  }
  mergeExternalPrototypeMap(*Config.InlineExternalPrototypes,
                            ParsedPrototypes);
  Config.ExternalPrototypeFiles.insert(
      Config.ExternalPrototypeFiles.end(),
      std::make_move_iterator(LoadedFiles.begin()),
      std::make_move_iterator(LoadedFiles.end()));
  return true;
}

namespace {

void addSelectorToJson(Object &Out, const NativeFunctionSelector &Selector) {
  if (Selector.Name) {
    Out["name"] = *Selector.Name;
  }
  if (Selector.Glob) {
    Out["glob"] = *Selector.Glob;
  }
  if (Selector.Symbol) {
    Out["symbol"] = *Selector.Symbol;
  }
  if (Selector.Address) {
    Out["address"] = *Selector.Address;
  }
  if (Selector.Optional) {
    Out["optional"] = true;
  }
}

void addSelectorsToJson(Object &Out, StringRef Key,
                        const std::vector<NativeFunctionSelector> &Selectors) {
  Array Items;
  for (const NativeFunctionSelector &Selector : Selectors) {
    Object Item;
    addSelectorToJson(Item, Selector);
    Items.push_back(std::move(Item));
  }
  Out[Key] = std::move(Items);
}

Object selectorArrayToJson(
    const std::vector<NativeFunctionSelector> &Selectors) {
  Array Items;
  for (const NativeFunctionSelector &Selector : Selectors) {
    Object Item;
    addSelectorToJson(Item, Selector);
    Items.push_back(std::move(Item));
  }
  return Object{{"select", std::move(Items)}};
}

StringRef prototypeValueTypeName(NativeExternalPrototype::ValueType Type) {
  switch (Type) {
  case NativeExternalPrototype::ValueType::I8:
    return "i8";
  case NativeExternalPrototype::ValueType::I32:
    return "i32";
  case NativeExternalPrototype::ValueType::I64:
    return "i64";
  case NativeExternalPrototype::ValueType::PointerSized:
    return "ptr";
  case NativeExternalPrototype::ValueType::Float:
    return "float";
  case NativeExternalPrototype::ValueType::Double:
    return "double";
  case NativeExternalPrototype::ValueType::LongDouble:
    return "long_double";
  case NativeExternalPrototype::ValueType::Vector128:
    return "xmm128";
  }
  return "i64";
}

Object registerSlotToJson(const NativeRegisterSlotSpec &Spec) {
  Object Slot;
  Slot["register"] = Spec.Register;
  if (Spec.Width != 0) {
    Slot["width"] = static_cast<int64_t>(Spec.Width);
  }
  return Slot;
}

Array registerSlotsToJson(const std::vector<NativeRegisterSlotSpec> &Specs) {
  Array Slots;
  for (const NativeRegisterSlotSpec &Spec : Specs) {
    Slots.push_back(registerSlotToJson(Spec));
  }
  return Slots;
}

Object externalPrototypeToJson(const NativeExternalPrototype &Prototype) {
  Object Out;
  Out["fixed_args"] = static_cast<int64_t>(Prototype.FixedArgs);
  if (Prototype.VarArg) {
    Out["vararg"] = true;
  }
  if (Prototype.NoReturn) {
    Out["noreturn"] = true;
  }
  if (!Prototype.ReturnSlots.empty()) {
    Out["returns"] = registerSlotsToJson(Prototype.ReturnSlots);
  } else if (Prototype.TypedReturn) {
    Out["return"] = prototypeValueTypeName(*Prototype.TypedReturn);
  } else {
    Out["max_return_registers"] =
        static_cast<int64_t>(Prototype.MaxReturnRegisters);
  }
  if (Prototype.MaxArgs != 0) {
    Out["max_args"] = static_cast<int64_t>(Prototype.MaxArgs);
  }
  if (!Prototype.TypedParams.empty()) {
    Array Types;
    for (NativeExternalPrototype::ValueType Type : Prototype.TypedParams) {
      Types.push_back(prototypeValueTypeName(Type));
    }
    Out["params"] = std::move(Types);
  }
  if (!Prototype.CallingConvention.empty()) {
    Out["calling_convention"] = Prototype.CallingConvention;
  }
  if (!Prototype.ParamSlots.empty()) {
    Out["param_slots"] = registerSlotsToJson(Prototype.ParamSlots);
  }
  return Out;
}

Object externalPrototypeMapToJson(const NativeExternalPrototypeMap &Map) {
  Object Out;
  for (const auto &Entry : Map) {
    Out[Entry.first] = externalPrototypeToJson(Entry.second);
  }
  return Out;
}

Object callsiteHintToJson(const NativeCallsiteHint &Hint) {
  Object Out;
  Out["caller"] = Hint.Caller;
  if (!Hint.Callee.empty()) {
    Out["callee"] = Hint.Callee;
  }
  if (!Hint.Block.empty()) {
    Out["block"] = Hint.Block;
  }
  if (Hint.Indirect) {
    Out["indirect"] = true;
  }
  if (Hint.Occurrence != 0) {
    Out["occurrence"] = static_cast<int64_t>(Hint.Occurrence);
  }
  if (Hint.FuncOccurrence) {
    Out["func_occurrence"] = static_cast<int64_t>(*Hint.FuncOccurrence);
  }
  if (Hint.VarArgIntArgs) {
    Out["vararg_int_args"] = static_cast<int64_t>(*Hint.VarArgIntArgs);
  }
  if (Hint.VarArgFloatArgs) {
    Out["vararg_float_args"] = static_cast<int64_t>(*Hint.VarArgFloatArgs);
  }
  if (Hint.StackArgBytes) {
    Out["stack_arg_bytes"] = static_cast<int64_t>(*Hint.StackArgBytes);
  }
  if (Hint.Params) {
    Out["params"] = registerSlotsToJson(*Hint.Params);
  }
  if (Hint.Returns) {
    Out["returns"] = registerSlotsToJson(*Hint.Returns);
  }
  if (Hint.Preserves) {
    Out["preserves"] = registerSlotsToJson(*Hint.Preserves);
  }
  if (Hint.NoReturn) {
    Out["noreturn"] = *Hint.NoReturn;
  }
  return Out;
}

// --- 调用点语义提示统一匹配 ------------------------------------------------

bool callsiteHintIdentityMatches(const NativeCallsiteHint &Hint,
                                 const llvm::CallBase &Call) {
  const llvm::Function *Function = Call.getFunction();
  if (Function == nullptr || Hint.Caller != Function->getName()) {
    return false;
  }
  llvm::Function *Callee = Call.getCalledFunction();
  if (Hint.Indirect) {
    return Callee == nullptr && !Call.isInlineAsm();
  }
  return Callee != nullptr && !Hint.Callee.empty() &&
         Callee->getName() == Hint.Callee;
}

unsigned callsiteBlockOccurrence(const NativeCallsiteHint &Hint,
                                 const llvm::CallBase &Call) {
  unsigned Occurrence = 0;
  const llvm::BasicBlock *Block = Call.getParent();
  if (Block == nullptr) {
    return Occurrence;
  }
  for (const llvm::Instruction &Inst : *Block) {
    if (&Inst == &Call) {
      break;
    }
    const auto *Candidate = llvm::dyn_cast<llvm::CallBase>(&Inst);
    if (Candidate != nullptr &&
        callsiteHintIdentityMatches(Hint, *Candidate)) {
      ++Occurrence;
    }
  }
  return Occurrence;
}

unsigned callsiteFunctionOccurrence(const NativeCallsiteHint &Hint,
                                    const llvm::CallBase &Call) {
  unsigned Occurrence = 0;
  const llvm::Function *Function = Call.getFunction();
  if (Function == nullptr) {
    return Occurrence;
  }
  for (const llvm::BasicBlock &Block : *Function) {
    for (const llvm::Instruction &Inst : Block) {
      if (&Inst == &Call) {
        return Occurrence;
      }
      const auto *Candidate = llvm::dyn_cast<llvm::CallBase>(&Inst);
      if (Candidate != nullptr &&
          callsiteHintIdentityMatches(Hint, *Candidate)) {
        ++Occurrence;
      }
    }
  }
  return Occurrence;
}

} // namespace

const NativeCallsiteHint *findNativeCallsiteHint(
    const llvm::CallBase &Call, llvm::ArrayRef<NativeCallsiteHint> Hints) {
  // 优先级 1：精确块内匹配；同时携带 func_occurrence 时两者必须一致。
  for (const NativeCallsiteHint &Hint : Hints) {
    if (Hint.Block.empty() || Call.getParent() == nullptr ||
        Call.getParent()->getName() != Hint.Block ||
        !callsiteHintIdentityMatches(Hint, Call)) {
      continue;
    }
    if (Hint.FuncOccurrence.has_value() &&
        callsiteFunctionOccurrence(Hint, Call) != *Hint.FuncOccurrence) {
      continue;
    }
    if (callsiteBlockOccurrence(Hint, Call) == Hint.Occurrence) {
      return &Hint;
    }
  }
  const llvm::Function *CallerFunction = Call.getFunction();
  if (CallerFunction == nullptr) {
    return nullptr;
  }
  // 优先级 2：func_occurrence 跨 stage 全函数稳定锚定。若 block 名已合并或
  // 复用到其他位置，以稳定的 func_occurrence 为准。
  for (const NativeCallsiteHint &Hint : Hints) {
    if (!Hint.FuncOccurrence.has_value() ||
        !callsiteHintIdentityMatches(Hint, Call)) {
      continue;
    }
    if (callsiteFunctionOccurrence(Hint, Call) == *Hint.FuncOccurrence) {
      return &Hint;
    }
  }
  // 优先级 3：无 block 的传统全函数 occurrence 匹配。
  for (const NativeCallsiteHint &Hint : Hints) {
    if (!Hint.Block.empty() || Hint.FuncOccurrence.has_value() ||
        !callsiteHintIdentityMatches(Hint, Call)) {
      continue;
    }
    if (callsiteFunctionOccurrence(Hint, Call) == Hint.Occurrence) {
      return &Hint;
    }
  }
  // 优先级 4：既有单调用点唯一回退（旧 block 名不存在且 occurrence==0）。
  for (const NativeCallsiteHint &Hint : Hints) {
    if (Hint.Block.empty() || Hint.FuncOccurrence.has_value() ||
        Hint.Occurrence != 0 || !callsiteHintIdentityMatches(Hint, Call)) {
      continue;
    }
    bool BlockExists = false;
    for (const llvm::BasicBlock &Block : *CallerFunction) {
      if (Block.getName() == Hint.Block) {
        BlockExists = true;
        break;
      }
    }
    if (BlockExists) {
      continue;
    }
    unsigned MatchingCalls = 0;
    for (const llvm::Instruction &Inst :
         llvm::instructions(*CallerFunction)) {
      const auto *Candidate = llvm::dyn_cast<llvm::CallBase>(&Inst);
      if (Candidate != nullptr &&
          callsiteHintIdentityMatches(Hint, *Candidate)) {
        ++MatchingCalls;
      }
    }
    if (MatchingCalls == 1) {
      return &Hint;
    }
  }
  return nullptr;
}

void warnUnmatchedNativeCallsiteHints(
    llvm::Module &Module, llvm::ArrayRef<NativeCallsiteHint> Hints,
    llvm::function_ref<bool(const NativeCallsiteHint &)> IsRelevant) {
  if (Hints.empty()) {
    return;
  }
  std::vector<unsigned> Matched(Hints.size(), 0);
  for (llvm::Function &Function : Module) {
    if (Function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &Inst : llvm::instructions(Function)) {
      auto *Call = llvm::dyn_cast<llvm::CallBase>(&Inst);
      if (Call == nullptr) {
        continue;
      }
      if (const NativeCallsiteHint *Hint =
              findNativeCallsiteHint(*Call, Hints)) {
        ++Matched[static_cast<size_t>(Hint - Hints.data())];
      }
    }
  }
  for (size_t I = 0; I < Hints.size(); ++I) {
    const NativeCallsiteHint &Hint = Hints[I];
    if (Matched[I] == 0 && IsRelevant(Hint)) {
      llvm::errs() << "warning: unmatched callsite semantic hint: caller="
                   << Hint.Caller << " callee=" << Hint.Callee
                   << " block=" << Hint.Block
                   << " occurrence=" << Hint.Occurrence;
      if (Hint.FuncOccurrence) {
        llvm::errs() << " func_occurrence=" << *Hint.FuncOccurrence;
      }
      llvm::errs() << "\n";
    }
  }
}

Object nativeStageOptionsToJson(const NativeStageConfig &Stage) {
  Object Options;
  switch (Stage.Kind) {
  case NativeStageKind::InstCombine:
    Options["early_cse"] = Stage.InstCombine.EarlyCSE;
    Options["bdce"] = Stage.InstCombine.Bdce;
    addSelectorsToJson(Options, "exclude", Stage.InstCombine.Exclude);
    break;
  case NativeStageKind::StackFrameRewrite:
    Options["rewrite_pads"] = Stage.StackFrameRewrite.RewritePads;
    Options["unknown_external_callee"] =
        Stage.StackFrameRewrite.UnknownExternalCallee;
    break;
  case NativeStageKind::LocalRegisterSSA: {
    const NativeLocalRegisterSSAConfig &Local = Stage.LocalRegisterSSA;
    Options["print_summary"] = Local.PrintSummary;
    Options["sound"] = Local.Sound;
    Options["standard_simplification"] = Local.StandardSimplification;
    Options["enable_vararg_recovery"] = Local.EnableVarArgRecovery;
    Options["use_live_out_facts"] = Local.UseLiveOutFacts;
    Options["external_prototypes"] = Local.ExternalPrototypes;
    Array Registers;
    for (const std::string &Register : Local.IgnoredRegisters) {
      Registers.push_back(Register);
    }
    Options["ignored_registers"] = std::move(Registers);
    break;
  }
  case NativeStageKind::RegisterDemandAnalysis: {
    const NativeRegisterDemandConfig &Demand = Stage.RegisterDemand;
    Options["print_summary"] = Demand.PrintSummary;
    Options["sound"] = Demand.Sound;
    Options["external_prototypes"] = Demand.ExternalPrototypes;
    Array Registers;
    for (const std::string &Register : Demand.IgnoredRegisters) {
      Registers.push_back(Register);
    }
    Options["ignored_registers"] = std::move(Registers);
    break;
  }
  case NativeStageKind::RegisterInterfaceRewrite: {
    const NativeRegisterInterfaceRewriteConfig &Rewrite =
        Stage.RegisterInterfaceRewrite;
    Options["print_summary"] = Rewrite.PrintSummary;
    Options["sound"] = Rewrite.Sound;
    Options["dry_run"] = Rewrite.DryRun;
    Options["external_prototypes"] = Rewrite.ExternalPrototypesJsonPath;
    Array Registers;
    for (const std::string &Register : Rewrite.IgnoredRegisters) {
      Registers.push_back(Register);
    }
    Options["ignored_registers"] = std::move(Registers);
    break;
  }
  case NativeStageKind::FunctionPointerPromotion:
  case NativeStageKind::PostRewritePeephole:
    break;
  case NativeStageKind::IROverride: {
    const NativeIROverrideOptions &Override = Stage.IROverride;
    Options["file"] = Override.File;
    addSelectorsToJson(Options, "select", Override.Select);
    Options["entry"] = Override.Entry;
    Options["allow_undefined"] = Override.AllowUndefined;
    Options["strip_debug"] = Override.StripDebug;
    Options["attributes_from"] =
        Override.AttributesFromOverride ? "override" : "target";
    break;
  }
  case NativeStageKind::RodataMaterialize: {
    const NativeRodataMaterializeConfig &Rodata = Stage.RodataMaterialize;
    Options["enable"] = Rodata.Enable;
    Options["materialize_strings"] = Rodata.MaterializeStrings;
    Options["materialize_direct_data"] = Rodata.MaterializeDirectData;
    Options["materialize_vtables"] = Rodata.MaterializeVTables;
    break;
  }
  case NativeStageKind::JumpTableSwitchIndex: {
    Options["enable"] = Stage.JumpTableSwitchIndex.Enable;
    break;
  }
  case NativeStageKind::FinalCleanup: {
    const NativeFinalCleanupOptions &Cleanup = Stage.FinalCleanup;
    switch (Cleanup.GlobalDce) {
    case NativeFinalCleanupOptions::GlobalDceMode::Auto:
      Options["global_dce"] = "auto";
      break;
    case NativeFinalCleanupOptions::GlobalDceMode::Enabled:
      Options["global_dce"] = true;
      break;
    case NativeFinalCleanupOptions::GlobalDceMode::Disabled:
      Options["global_dce"] = false;
      break;
    }
    Options["preserve_address_taken"] = Cleanup.PreserveAddressTaken;
    break;
  }
  case NativeStageKind::EraseDeadHelpers:
    break;
  }
  return Options;
}

void printNativeConfig(const NativeConfig &Config, llvm::raw_ostream &OS) {
  llvm::json::OStream J(OS, /*IndentSize=*/2);
  J.object([&] {
    J.attribute("schema_version", static_cast<int64_t>(Config.SchemaVersion));
    // 打印解析后的绝对 root：这样 --print-config 的产物存到任何目录都能复现
    // 同一次运行。手写配置通常不写 root，默认就是配置文件所在目录。
    if (!Config.RootPath.empty() && !Config.SourcePath.empty()) {
      J.attribute("root", Config.RootPath);
    }
    J.attributeBegin("pipeline");
    J.array([&] {
      for (const NativeStageConfig &Stage : Config.Pipeline) {
        J.object([&] {
          J.attribute("stage", Stage.Name);
          Object Options = nativeStageOptionsToJson(Stage);
          if (!Options.empty()) {
            J.attribute("options", Value(std::move(Options)));
          }
        });
      }
    });
    J.attributeEnd();
    if (!Config.Functions.empty()) {
      J.attributeBegin("functions");
      J.array([&] {
        for (const NativeFunctionConfig &Function : Config.Functions) {
          J.object([&] {
            Object Select;
            addSelectorToJson(Select, Function.Select);
            J.attribute("select", Value(std::move(Select)));
            if (Function.Pin) {
              J.attribute("pin", true);
            }
            if (Function.Signature.has_value()) {
              auto slotJson = [](const NativeRegisterSlotSpec &Spec) {
                Object Slot;
                Slot["register"] = Spec.Register;
                if (Spec.Width != 0) {
                  Slot["width"] = static_cast<int64_t>(Spec.Width);
                }
                return Slot;
              };
              Object Signature;
              if (Function.Signature->Params.has_value()) {
                Array Params;
                for (const NativeRegisterSlotSpec &Spec :
                     *Function.Signature->Params) {
                  Params.push_back(slotJson(Spec));
                }
                Signature["params"] = std::move(Params);
              }
              if (Function.Signature->Returns.has_value()) {
                Array Returns;
                for (const NativeRegisterSlotSpec &Spec :
                     *Function.Signature->Returns) {
                  Returns.push_back(slotJson(Spec));
                }
                Signature["returns"] = std::move(Returns);
              }
              J.attribute("signature", Value(std::move(Signature)));
            }
            if (Function.Preserves.has_value()) {
              auto slotJson = [](const NativeRegisterSlotSpec &Spec) {
                Object Slot;
                Slot["register"] = Spec.Register;
                if (Spec.Width != 0) {
                  Slot["width"] = static_cast<int64_t>(Spec.Width);
                }
                return Slot;
              };
              Array Preserves;
              for (const NativeRegisterSlotSpec &Spec :
                   *Function.Preserves) {
                Preserves.push_back(slotJson(Spec));
              }
              J.attribute("preserves", Value(std::move(Preserves)));
            }
            if (Function.AbiConvention != NativeFunctionConfig::Abi::Unset) {
              J.attribute("abi",
                          Function.AbiConvention ==
                                  NativeFunctionConfig::Abi::External
                              ? "external"
                              : "internal");
            }
            const NativeFunctionAttributes &Attributes = Function.Attributes;
            if (!Attributes.empty()) {
              Object Attrs;
              if (Attributes.NoReturn) {
                Attrs["noreturn"] = *Attributes.NoReturn;
              }
              if (Attributes.NoUnwind) {
                Attrs["nounwind"] = *Attributes.NoUnwind;
              }
              if (Attributes.WillReturn) {
                Attrs["willreturn"] = *Attributes.WillReturn;
              }
              if (Attributes.NoInline) {
                Attrs["noinline"] = *Attributes.NoInline;
              }
              if (Attributes.AlwaysInline) {
                Attrs["alwaysinline"] = *Attributes.AlwaysInline;
              }
              if (Attributes.Cold) {
                Attrs["cold"] = *Attributes.Cold;
              }
              if (Attributes.Memory) {
                Attrs["memory"] = *Attributes.Memory;
              }
              J.attribute("attributes", Value(std::move(Attrs)));
            }
          });
        }
      });
      J.attributeEnd();
    }
    if (Config.InlineExternalPrototypes) {
      J.attribute("external_prototypes",
                  Value(externalPrototypeMapToJson(
                      *Config.InlineExternalPrototypes)));
    }
    if (!Config.Callsites.empty()) {
      J.attributeBegin("callsites");
      J.array([&] {
        for (const NativeCallsiteHint &Hint : Config.Callsites) {
          J.value(Value(callsiteHintToJson(Hint)));
        }
      });
      J.attributeEnd();
    }
  });
  OS << "\n";
}

void printNativeStageOptions(const NativeStageConfig &Stage,
                             llvm::raw_ostream &OS) {
  Object Options = nativeStageOptionsToJson(Stage);
  OS << Value(std::move(Options));
}


// --- 选择器匹配 -------------------------------------------------------------

namespace {

bool globMatch(StringRef Pattern, StringRef Text) {
  size_t PatternIndex = 0;
  size_t TextIndex = 0;
  size_t StarIndex = StringRef::npos;
  size_t StarTextIndex = 0;
  while (TextIndex < Text.size()) {
    if (PatternIndex < Pattern.size() &&
        (Pattern[PatternIndex] == '?' ||
         Pattern[PatternIndex] == Text[TextIndex])) {
      ++PatternIndex;
      ++TextIndex;
    } else if (PatternIndex < Pattern.size() &&
               Pattern[PatternIndex] == '*') {
      StarIndex = PatternIndex++;
      StarTextIndex = TextIndex;
    } else if (StarIndex != StringRef::npos) {
      PatternIndex = StarIndex + 1;
      TextIndex = ++StarTextIndex;
    } else {
      return false;
    }
  }
  while (PatternIndex < Pattern.size() && Pattern[PatternIndex] == '*') {
    ++PatternIndex;
  }
  return PatternIndex == Pattern.size();
}

const NativeFunctionIdentity *
lookupIdentity(llvm::ArrayRef<NativeFunctionIdentity> Identities,
               StringRef Name) {
  for (const NativeFunctionIdentity &Identity : Identities) {
    if (Identity.Name == Name) {
      return &Identity;
    }
  }
  return nullptr;
}

} // namespace

bool nativeSelectorMatches(const NativeFunctionSelector &Selector,
                           StringRef FunctionName,
                           const NativeFunctionIdentity *Identity) {
  if (Selector.Name && *Selector.Name != FunctionName) {
    return false;
  }
  if (Selector.Glob && !globMatch(*Selector.Glob, FunctionName)) {
    return false;
  }
  if (Selector.Symbol &&
      (Identity == nullptr || Identity->Symbol != *Selector.Symbol)) {
    return false;
  }
  if (Selector.Address &&
      (Identity == nullptr || Identity->Address != *Selector.Address)) {
    return false;
  }
  return true;
}

bool resolveNativeFunctionSelectors(
    llvm::Module &Module, llvm::ArrayRef<NativeFunctionIdentity> Identities,
    llvm::ArrayRef<NativeFunctionSelector> Selectors, StringRef Path,
    bool IncludeDeclarations, std::set<std::string> &Out, std::string &Error) {
  for (size_t I = 0; I < Selectors.size(); ++I) {
    const NativeFunctionSelector &Selector = Selectors[I];
    bool Matched = false;
    for (llvm::Function &Function : Module) {
      if (Function.isDeclaration() && !IncludeDeclarations) {
        continue;
      }
      const NativeFunctionIdentity *Identity =
          lookupIdentity(Identities, Function.getName());
      if (!nativeSelectorMatches(Selector, Function.getName(), Identity)) {
        continue;
      }
      Matched = true;
      Out.insert(Function.getName().str());
    }
    if (!Matched) {
      if (Selector.Optional) {
        llvm::errs() << "warning: " << Path << "[" << I
                     << "]: select matched no function\n";
        continue;
      }
      Error =
          (Path + "[" + llvm::Twine(I) + "]: select matched no function").str();
      return false;
    }
  }
  return true;
}


std::string nativeConfigSha256(const NativeConfig &Config) {
  std::string Text;
  llvm::raw_string_ostream Stream(Text);
  printNativeConfig(Config, Stream);
  Stream.flush();
  llvm::SHA256 Hash;
  Hash.update(Text);
  return llvm::toHex(Hash.final(), /*LowerCase=*/true);
}

llvm::json::Object nativeConfigManifest(const NativeConfig &Config) {
  llvm::json::Object Manifest;
  Manifest["schema_version"] = static_cast<int64_t>(Config.SchemaVersion);
  Manifest["sha256"] = nativeConfigSha256(Config);
  if (!Config.SourcePath.empty()) {
    Manifest["config"] = Config.SourcePath;
  }
  llvm::json::Array Files;
  std::set<std::string> SeenExternalPrototypes;
  auto addExternalPrototypeFile = [&](const std::string &Path,
                                      const std::string &Sha256) {
    if (Path.empty() || !SeenExternalPrototypes.insert(Path).second) {
      return;
    }
    llvm::json::Object File;
    File["role"] = "external_prototypes";
    File["path"] = Path;
    File["sha256"] = Sha256;
    Files.push_back(std::move(File));
  };
  for (const auto &Entry : Config.ExternalPrototypeFiles) {
    addExternalPrototypeFile(Entry.first, Entry.second);
  }
  for (const NativeStageConfig &Stage : Config.Pipeline) {
    switch (Stage.Kind) {
    case NativeStageKind::LocalRegisterSSA:
      addExternalPrototypeFile(
          Stage.LocalRegisterSSA.ResolvedExternalPrototypes,
          Stage.LocalRegisterSSA.ExternalPrototypesSha256);
      break;
    case NativeStageKind::RegisterDemandAnalysis:
      addExternalPrototypeFile(
          Stage.RegisterDemand.ResolvedExternalPrototypes,
          Stage.RegisterDemand.ExternalPrototypesSha256);
      break;
    case NativeStageKind::RegisterInterfaceRewrite:
      addExternalPrototypeFile(
          Stage.RegisterInterfaceRewrite.ResolvedExternalPrototypes,
          Stage.RegisterInterfaceRewrite.ExternalPrototypesSha256);
      break;
    default:
      break;
    }
    if (Stage.Kind == NativeStageKind::IROverride) {
      llvm::json::Object File;
      File["role"] = "ir_override";
      File["path"] = Stage.IROverride.ResolvedFile;
      File["sha256"] = Stage.IROverride.Sha256;
      Files.push_back(std::move(File));
    }
  }
  Manifest["files"] = std::move(Files);
  return Manifest;
}

void attachNativeConfigMetadata(llvm::Module &Module,
                                const NativeConfig &Config) {
  if (Config.SourcePath.empty()) {
    return;
  }
  llvm::LLVMContext &Context = Module.getContext();
  llvm::NamedMDNode *Node =
      Module.getOrInsertNamedMetadata("notdec.config");
  llvm::Metadata *Header[] = {
      llvm::MDString::get(Context, "schema_version"),
      llvm::MDString::get(
          Context, llvm::Twine(Config.SchemaVersion).str()),
      llvm::MDString::get(Context, "sha256"),
      llvm::MDString::get(Context, nativeConfigSha256(Config)),
      llvm::MDString::get(Context, "source"),
      llvm::MDString::get(Context, Config.SourcePath),
  };
  Node->addOperand(llvm::MDNode::get(Context, Header));
  std::set<std::string> SeenExternalPrototypes;
  auto addExternalPrototypeNode = [&](const std::string &Path,
                                      const std::string &Sha256) {
    if (Path.empty() || !SeenExternalPrototypes.insert(Path).second) {
      return;
    }
    llvm::Metadata *Fields[] = {
        llvm::MDString::get(Context, "file"),
        llvm::MDString::get(Context, "external_prototypes"),
        llvm::MDString::get(Context, Path),
        llvm::MDString::get(Context, Sha256),
    };
    Node->addOperand(llvm::MDNode::get(Context, Fields));
  };
  for (const auto &Entry : Config.ExternalPrototypeFiles) {
    addExternalPrototypeNode(Entry.first, Entry.second);
  }
  for (const NativeStageConfig &Stage : Config.Pipeline) {
    switch (Stage.Kind) {
    case NativeStageKind::LocalRegisterSSA:
      addExternalPrototypeNode(
          Stage.LocalRegisterSSA.ResolvedExternalPrototypes,
          Stage.LocalRegisterSSA.ExternalPrototypesSha256);
      break;
    case NativeStageKind::RegisterDemandAnalysis:
      addExternalPrototypeNode(Stage.RegisterDemand.ResolvedExternalPrototypes,
                               Stage.RegisterDemand.ExternalPrototypesSha256);
      break;
    case NativeStageKind::RegisterInterfaceRewrite:
      addExternalPrototypeNode(
          Stage.RegisterInterfaceRewrite.ResolvedExternalPrototypes,
          Stage.RegisterInterfaceRewrite.ExternalPrototypesSha256);
      break;
    default:
      break;
    }
    if (Stage.Kind == NativeStageKind::IROverride) {
      llvm::Metadata *Fields[] = {
          llvm::MDString::get(Context, "file"),
          llvm::MDString::get(Context, "ir_override"),
          llvm::MDString::get(Context, Stage.IROverride.ResolvedFile),
          llvm::MDString::get(Context, Stage.IROverride.Sha256),
      };
      Node->addOperand(llvm::MDNode::get(Context, Fields));
    }
  }
}

} // namespace notdec::bin2llvm
