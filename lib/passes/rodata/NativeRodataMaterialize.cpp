#include "notdec-bin2llvm/passes/rodata/NativeRodataMaterialize.h"

#include "notdec-bin2llvm/link/NativeAddressResolver.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {
namespace {

constexpr unsigned MaxPointerUseDepth = 8;

std::string hexAddress(uint64_t value) {
  return llvm::utohexstr(value, /*LowerCase=*/true);
}

bool isPrintableCStringByte(uint8_t byte) {
  if (byte >= 0x20 && byte <= 0x7e) {
    return true;
  }
  switch (byte) {
  case '\t':
  case '\n':
  case '\v':
  case '\f':
  case '\r':
    return true;
  default:
    return false;
  }
}

// Decode a bounded printable NUL-terminated C string at va.  The returned
// vector includes the terminating NUL byte.
std::optional<std::vector<uint8_t>>
decodeCStringAt(const NativeAddressResolver &resolver, uint64_t va,
                uint64_t maxBytes) {
  auto prefix = resolver.readImmutableDataPrefix(va, maxBytes);
  if (!prefix.has_value()) {
    return std::nullopt;
  }
  auto nul = std::find(prefix->begin(), prefix->end(), uint8_t{0});
  if (nul == prefix->end() || nul == prefix->begin()) {
    return std::nullopt;
  }
  const size_t length = static_cast<size_t>(nul - prefix->begin());
  for (size_t index = 0; index < length; ++index) {
    if (!isPrintableCStringByte((*prefix)[index])) {
      return std::nullopt;
    }
  }
  return std::vector<uint8_t>(prefix->begin(), prefix->begin() + length + 1);
}

// Recognize an empty C string formed by reusing the terminating NUL byte of a
// preceding linker-merged .rodata string (e.g. the string suffix table).
// This is deliberately very conservative: the byte at va must be NUL inside
// immutable read-only data, and the immediately preceding byte (va - 1) must
// also be immutable read-only data holding a printable C-string byte.  The two
// bytes must be contiguous within one immutable segment; a single 2-byte read
// prevents pairing bytes across adjacent independent segments.  That rejects
// zero-fill alignment padding, zero-initialized data, and segment-start NUL
// bytes while accepting a NUL that directly follows a printable string.
std::optional<std::vector<uint8_t>>
decodeSharedEmptyCStringAt(const NativeAddressResolver &resolver,
                           uint64_t va) {
  if (va == 0 || !resolver.isImmutableDataAddress(va)) {
    return std::nullopt;
  }
  auto pair = resolver.readImmutableDataPrefix(va - 1, 2);
  if (!pair.has_value() || pair->size() != 2 ||
      !isPrintableCStringByte((*pair)[0]) || (*pair)[1] != 0) {
    return std::nullopt;
  }
  return std::vector<uint8_t>{0};
}

struct PointerUseExtent {
  bool HasUnknownUse = false;
  bool HasUnknownOffset = false;
  bool HasDynamicPointerArithmetic = false;
  bool HasOverflow = false;
  bool HasKnownAccess = false;
  uint64_t MaxEnd = 0;
};

uint64_t checkedAdd(uint64_t lhs, uint64_t rhs, bool &overflow) {
  if (lhs > UINT64_MAX - rhs) {
    overflow = true;
    return UINT64_MAX;
  }
  return lhs + rhs;
}

void analyzePointerUses(const llvm::Value *value,
                        const llvm::DataLayout &dataLayout, uint64_t baseOffset,
                        unsigned depth,
                        llvm::SmallPtrSetImpl<const llvm::Value *> &visited,
                        PointerUseExtent &extent) {
  auto markUnknownUse = [&extent, baseOffset]() {
    extent.HasUnknownUse = true;
    if (baseOffset > 0) {
      extent.HasUnknownOffset = true;
    }
  };
  if (value == nullptr || depth > MaxPointerUseDepth) {
    if (depth > MaxPointerUseDepth) {
      // Truncating the walk must never look like a safe bound (e.g. a shallow
      // chain that silently stops at offset 0 and materializes a short
      // string).
      extent.HasUnknownOffset = true;
    }
    markUnknownUse();
    return;
  }
  if (!visited.insert(value).second) {
    markUnknownUse();
    return;
  }
  for (const llvm::Use &use : value->uses()) {
    const llvm::User *user = use.getUser();
    if (user == nullptr) {
      continue;
    }
    if (const auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
      if (use.getOperandNo() != 0) {
        markUnknownUse();
        continue;
      }
      llvm::TypeSize size = dataLayout.getTypeStoreSize(load->getType());
      if (size.isScalable() || size.getFixedValue() == 0) {
        markUnknownUse();
        continue;
      }
      uint64_t end = checkedAdd(baseOffset, size.getFixedValue(),
                                extent.HasOverflow);
      extent.MaxEnd = std::max(extent.MaxEnd, end);
      extent.HasKnownAccess = true;
      continue;
    }
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
      if (use.getOperandNo() != 1) {
        markUnknownUse();
        continue;
      }
      llvm::TypeSize size = dataLayout.getTypeStoreSize(
          store->getValueOperand()->getType());
      if (size.isScalable() || size.getFixedValue() == 0) {
        markUnknownUse();
        continue;
      }
      uint64_t end = checkedAdd(baseOffset, size.getFixedValue(),
                                extent.HasOverflow);
      extent.MaxEnd = std::max(extent.MaxEnd, end);
      extent.HasKnownAccess = true;
      continue;
    }
    if (const auto *gep =
            llvm::dyn_cast<llvm::GEPOperator>(const_cast<llvm::User *>(user))) {
      if (use.getOperandNo() != 0 || gep->getOperand(0) != value) {
        markUnknownUse();
        continue;
      }
      const unsigned bits = dataLayout.getIndexTypeSizeInBits(gep->getType());
      if (bits == 0 || bits > 64 ||
          (bits < 64 && baseOffset > ((uint64_t{1} << bits) - 1))) {
        markUnknownUse();
        extent.HasDynamicPointerArithmetic = true;
        continue;
      }
      llvm::APInt offset(bits, baseOffset);
      if (!gep->accumulateConstantOffset(dataLayout, offset) ||
          offset.isNegative() || offset.getActiveBits() > 64) {
        markUnknownUse();
        extent.HasDynamicPointerArithmetic = true;
        continue;
      }
      analyzePointerUses(gep, dataLayout, offset.getZExtValue(), depth + 1,
                         visited, extent);
      continue;
    }
    if (const auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
      if ((llvm::isa<llvm::BitCastInst>(cast) ||
           llvm::isa<llvm::AddrSpaceCastInst>(cast)) &&
          use.getOperandNo() == 0) {
        analyzePointerUses(cast, dataLayout, baseOffset, depth + 1, visited,
                           extent);
        continue;
      }
      markUnknownUse();
      continue;
    }
    if (const auto *expr = llvm::dyn_cast<llvm::ConstantExpr>(user)) {
      if ((expr->getOpcode() == llvm::Instruction::BitCast ||
           expr->getOpcode() == llvm::Instruction::AddrSpaceCast) &&
          use.getOperandNo() == 0) {
        analyzePointerUses(expr, dataLayout, baseOffset, depth + 1, visited,
                           extent);
        continue;
      }
      if (expr->getOpcode() == llvm::Instruction::GetElementPtr) {
        // Handled by the GEPOperator branch above; reaching here means an
        // unexpected operand position.
        markUnknownUse();
        continue;
      }
      markUnknownUse();
      continue;
    }
    markUnknownUse();
  }
}

enum class OperandKind {
  CallArg,
  StoreValue,
  SelectTrue,
  SelectFalse,
  PhiIncoming,
  ReturnValue,
  ZExtOperand,
};

struct OperandRewrite {
  llvm::Instruction *Instruction = nullptr;
  OperandKind Kind = OperandKind::CallArg;
  unsigned Index = 0;
  uint64_t VA = 0;
  unsigned BitWidth = 0;
  bool IsVTableAddressPoint = false;
};

struct IntToPtrRewrite {
  llvm::IntToPtrInst *Instruction = nullptr;
  uint64_t VA = 0;
  bool IsVTableAddressPoint = false;
};

struct MaterializedExprVA {
  llvm::ConstantExpr *Expression = nullptr;
  uint64_t VA = 0;
  bool IsVTableAddressPoint = false;
};

// On 64-bit targets, lifted x86-64 small-model code often carries a 32-bit
// address through `mov r32, imm32` (zero-extended at use time), so the address
// arrives as an `i32` PHI/select followed by `zext i32 -> i64`.  Treat such a
// narrow value as pointer/address-like only when every use flows through
// narrow PHI/select forwarding or a `zext` to pointer width into a wide
// address sink (call argument, store value, return value, inttoptr, or wide
// PHI/select forwarding), and never into arithmetic/compare/shift/etc.
bool isAddressContextOn64Bit(const llvm::Value *start) {
  if (start == nullptr || !start->getType()->isIntegerTy()) {
    return false;
  }
  constexpr unsigned PointerBits = 64;
  llvm::SmallVector<const llvm::Value *, 16> worklist;
  llvm::SmallPtrSet<const llvm::Value *, 32> visited;
  bool hasSink = false;
  worklist.push_back(start);
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!visited.insert(value).second) {
      continue;
    }
    if (value->use_empty()) {
      return false;
    }
    const unsigned width = value->getType()->getIntegerBitWidth();
    if (width != 32 && width != PointerBits) {
      return false;
    }
    const bool narrow = width == 32;
    for (const llvm::Use &use : value->uses()) {
      const llvm::User *user = use.getUser();
      if (user == nullptr) {
        return false;
      }
      if (narrow) {
        if (const auto *zext = llvm::dyn_cast<llvm::ZExtInst>(user)) {
          if (zext->getOperand(0) != value ||
              !zext->getType()->isIntegerTy(PointerBits)) {
            return false;
          }
          worklist.push_back(zext);
          continue;
        }
        if (const auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
          if (intToPtr->getOperand(0) != value ||
              intToPtr->getType()->getPointerAddressSpace() != 0) {
            return false;
          }
          hasSink = true;
          continue;
        }
        if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
          if (phi->getType() != value->getType()) {
            return false;
          }
          worklist.push_back(phi);
          continue;
        }
        if (const auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
          if (select->getType() != value->getType() ||
              select->getCondition() == value) {
            return false;
          }
          worklist.push_back(select);
          continue;
        }
        return false;
      }
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        if (call->isInlineAsm() || !call->isArgOperand(&use)) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getValueOperand() != value) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(user)) {
        if (ret->getReturnValue() != value) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (intToPtr->getOperand(0) != value ||
            intToPtr->getType()->getPointerAddressSpace() != 0) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
        if (phi->getType() != value->getType()) {
          return false;
        }
        worklist.push_back(phi);
        continue;
      }
      if (const auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
        if (select->getType() != value->getType() ||
            select->getCondition() == value) {
          return false;
        }
        worklist.push_back(select);
        continue;
      }
      return false;
    }
  }
  return hasSink;
}

// 32-bit counterpart of the address-context check above: a pointer-width i32
// value is only considered address-like when every use is a store value, call
// argument, return value, inttoptr, or a same-type PHI/select forwarding to
// one of those sinks.  Any arithmetic/compare/shift consumer rejects the whole
// closure.
bool isAddressContextOn32Bit(const llvm::Value *start) {
  if (start == nullptr || !start->getType()->isIntegerTy(32)) {
    return false;
  }
  llvm::SmallVector<const llvm::Value *, 16> worklist;
  llvm::SmallPtrSet<const llvm::Value *, 32> visited;
  bool hasSink = false;
  worklist.push_back(start);
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!visited.insert(value).second) {
      continue;
    }
    if (value->use_empty()) {
      return false;
    }
    for (const llvm::Use &use : value->uses()) {
      const llvm::User *user = use.getUser();
      if (user == nullptr) {
        return false;
      }
      if (const auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        if (call->isInlineAsm() || !call->isArgOperand(&use)) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getValueOperand() != value) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *ret = llvm::dyn_cast<llvm::ReturnInst>(user)) {
        if (ret->getReturnValue() != value) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (intToPtr->getOperand(0) != value ||
            intToPtr->getType()->getPointerAddressSpace() != 0) {
          return false;
        }
        hasSink = true;
        continue;
      }
      if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
        if (phi->getType() != value->getType()) {
          return false;
        }
        worklist.push_back(phi);
        continue;
      }
      if (const auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
        if (select->getType() != value->getType() ||
            select->getCondition() == value) {
          return false;
        }
        worklist.push_back(select);
        continue;
      }
      return false;
    }
  }
  return hasSink;
}

class RodataMaterializer {
public:
  RodataMaterializer(llvm::Module &module,
                     const NativeRodataMaterializeOptions &options)
      : Module(module), Options(options), Resolver(*options.Resolver) {}

  NativeRodataMaterializeSummary run();

private:
  struct GlobalRecord {
    llvm::GlobalVariable *Global = nullptr;
    uint64_t Size = 0;
    bool IsString = false;
    std::string Name;
  };

  std::string uniqueGlobalName(llvm::StringRef base) const;
  std::string uniqueModuleValueName(llvm::StringRef base) const;
  llvm::GlobalVariable *createGlobal(llvm::StringRef name,
                                     llvm::ArrayRef<uint8_t> bytes,
                                     bool isString);
  llvm::GlobalVariable *
  getOrCreateStringGlobal(uint64_t va,
                          const std::vector<uint8_t> &bytesWithNul);
  llvm::GlobalVariable *getOrCreateDataGlobal(uint64_t va,
                                              llvm::ArrayRef<uint8_t> bytes);
  llvm::Constant *getOrCreateTypeInfoConstant(
      const CxxVTableSubTableEntry &subTable);
  bool validateVTableGroup(const CxxVTableGroupEntry &group) const;
  llvm::Constant *getOrCreateVTableAddressPoint(uint64_t va);
  llvm::Constant *materializeIntToPtr(llvm::Value *pointerValue,
                                      unsigned pointerBits, bool &usedData,
                                      bool &usedVTable);
  void scanFunction(llvm::Function &function, unsigned pointerBits,
                    llvm::SmallPtrSetImpl<llvm::Constant *> &visitedConstants,
                    std::vector<OperandRewrite> &operandRewrites,
                    std::vector<IntToPtrRewrite> &instRewrites);
  void collectIntToPtrExprs(
      llvm::Constant *constant,
      llvm::SmallPtrSetImpl<llvm::Constant *> &visited,
      llvm::SmallVectorImpl<llvm::ConstantExpr *> &expressions);
  llvm::Constant *replaceMaterializedIntToPtrs(
      llvm::Constant *constant,
      const std::map<llvm::ConstantExpr *, llvm::Constant *> &replacements);
  void rewriteConstantExprOperands(
      const std::vector<llvm::Function *> &scannedFunctions);

  llvm::Module &Module;
  const NativeRodataMaterializeOptions &Options;
  const NativeAddressResolver &Resolver;
  NativeRodataMaterializeSummary Summary;
  std::map<uint64_t, GlobalRecord> GlobalsByVA;
  // Preserve discovery order (module/instruction/operand order) instead of
  // pointer-keyed map order.
  std::vector<MaterializedExprVA> MaterializedExprVAs;
  bool VTableMaterializationEnabled = false;
  std::map<size_t, llvm::GlobalVariable *> VTableGlobalsByGroupIndex;
  std::map<uint64_t, llvm::Constant *> VTableAddressPointsByVA;
  std::map<uint64_t, llvm::GlobalVariable *> RttiGlobalsByAddress;
  std::map<std::string, llvm::GlobalVariable *> RttiGlobalsBySymbolName;
};

std::string RodataMaterializer::uniqueGlobalName(llvm::StringRef base) const {
  std::string candidate = base.str();
  unsigned suffix = 1;
  while (Module.getNamedGlobal(candidate) != nullptr) {
    candidate = (base + "_" + llvm::Twine(suffix++)).str();
  }
  return candidate;
}

std::string
RodataMaterializer::uniqueModuleValueName(llvm::StringRef base) const {
  std::string candidate = base.str();
  unsigned suffix = 1;
  while (Module.getNamedValue(candidate) != nullptr) {
    candidate = (base + "_" + llvm::Twine(suffix++)).str();
  }
  return candidate;
}

llvm::GlobalVariable *
RodataMaterializer::createGlobal(llvm::StringRef name,
                                 llvm::ArrayRef<uint8_t> bytes,
                                 bool isString) {
  llvm::LLVMContext &context = Module.getContext();
  llvm::Constant *initializer = nullptr;
  if (isString) {
    llvm::StringRef text(reinterpret_cast<const char *>(bytes.data()),
                         bytes.size());
    if (!text.empty() && text.back() == '\0') {
      text = text.drop_back();
    }
    initializer = llvm::ConstantDataArray::getString(context, text,
                                                     /*AddNull=*/true);
  } else {
    initializer = llvm::ConstantDataArray::get(context, bytes);
  }
  auto *global = new llvm::GlobalVariable(
      Module, initializer->getType(), /*isConstant=*/true,
      llvm::GlobalValue::PrivateLinkage, initializer, name);
  global->setUnnamedAddr(isString ? llvm::GlobalValue::UnnamedAddr::Global
                                  : llvm::GlobalValue::UnnamedAddr::None);
  global->setAlignment(llvm::Align(1));
  return global;
}

llvm::GlobalVariable *
RodataMaterializer::getOrCreateStringGlobal(
    uint64_t va, const std::vector<uint8_t> &bytesWithNul) {
  auto existing = GlobalsByVA.find(va);
  if (existing != GlobalsByVA.end()) {
    if (existing->second.Size >= bytesWithNul.size()) {
      return existing->second.Global;
    }
    GlobalRecord &record = existing->second;
    llvm::GlobalVariable *replacement =
        createGlobal(uniqueGlobalName(record.Name + ".upgrade"),
                     bytesWithNul, /*isString=*/true);
    record.Global->replaceAllUsesWith(replacement);
    record.Global->eraseFromParent();
    replacement->setName(record.Name);
    record.Global = replacement;
    record.Size = bytesWithNul.size();
    record.IsString = true;
    ++Summary.DataGlobalsUpgraded;
    return replacement;
  }
  const std::string base = ".str." + hexAddress(va);
  const std::string name = uniqueGlobalName(base);
  llvm::GlobalVariable *global =
      createGlobal(name, bytesWithNul, /*isString=*/true);
  GlobalsByVA[va] =
      GlobalRecord{global, bytesWithNul.size(), /*IsString=*/true, name};
  ++Summary.StringGlobalsCreated;
  return global;
}

llvm::GlobalVariable *
RodataMaterializer::getOrCreateDataGlobal(uint64_t va,
                                          llvm::ArrayRef<uint8_t> bytes) {
  auto existing = GlobalsByVA.find(va);
  if (existing != GlobalsByVA.end()) {
    if (existing->second.Size >= bytes.size()) {
      return existing->second.Global;
    }
    GlobalRecord &record = existing->second;
    llvm::GlobalVariable *replacement =
        createGlobal(uniqueGlobalName(record.Name + ".upgrade"), bytes,
                     /*isString=*/false);
    record.Global->replaceAllUsesWith(replacement);
    record.Global->eraseFromParent();
    replacement->setName(record.Name);
    record.Global = replacement;
    record.Size = bytes.size();
    record.IsString = false;
    ++Summary.DataGlobalsUpgraded;
    return replacement;
  }
  const std::string base = "__notdec_rodata_" + hexAddress(va);
  const std::string name = uniqueGlobalName(base);
  llvm::GlobalVariable *global =
      createGlobal(name, bytes, /*isString=*/false);
  GlobalsByVA[va] =
      GlobalRecord{global, bytes.size(), /*IsString=*/false, name};
  ++Summary.DataGlobalsCreated;
  return global;
}

llvm::Constant *RodataMaterializer::getOrCreateTypeInfoConstant(
    const CxxVTableSubTableEntry &subTable) {
  const uint64_t typeInfoAddress = subTable.TypeInfoAddress;
  const std::string &symbol = subTable.TypeInfoSymbol;
  if (typeInfoAddress != 0) {
    auto found = RttiGlobalsByAddress.find(typeInfoAddress);
    if (found != RttiGlobalsByAddress.end()) {
      return found->second;
    }
  } else {
    auto found = RttiGlobalsBySymbolName.find(symbol);
    if (found != RttiGlobalsBySymbolName.end()) {
      return found->second;
    }
  }

  llvm::GlobalVariable *resolved = nullptr;
  if (!symbol.empty()) {
    llvm::Value *existing = Module.getNamedValue(symbol);
    if (auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(existing)) {
      resolved = global;
    } else if (existing == nullptr) {
      resolved = new llvm::GlobalVariable(
          Module, llvm::PointerType::get(Module.getContext(), 0),
          /*isConstant=*/true, llvm::GlobalValue::ExternalLinkage,
          /*Initializer=*/nullptr, symbol);
    }
  }
  if (resolved != nullptr) {
    if (typeInfoAddress != 0) {
      RttiGlobalsByAddress[typeInfoAddress] = resolved;
    } else {
      RttiGlobalsBySymbolName[symbol] = resolved;
    }
    return resolved;
  }

  llvm::LLVMContext &context = Module.getContext();
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  llvm::ArrayType *arrayTy = llvm::ArrayType::get(ptrTy, 1);
  const std::string base = "notdec.rtti." + hexAddress(typeInfoAddress);
  const std::string name = uniqueModuleValueName(base);
  // Non-null address marker for an unresolvable RTTI object: the [1 x ptr]
  // zeroinitializer only preserves a distinct, non-null pointer identity; it
  // is not a dereferenceable Itanium type_info object layout.
  auto *global = new llvm::GlobalVariable(
      Module, arrayTy, /*isConstant=*/true, llvm::GlobalValue::InternalLinkage,
      llvm::ConstantAggregateZero::get(arrayTy), name);
  global->setAlignment(llvm::Align(Resolver.pointerByteSize()));
  if (typeInfoAddress != 0) {
    RttiGlobalsByAddress[typeInfoAddress] = global;
  } else {
    RttiGlobalsBySymbolName[symbol] = global;
  }
  return global;
}

bool RodataMaterializer::validateVTableGroup(
    const CxxVTableGroupEntry &group) const {
  if (group.TotalWordCount == 0 || group.TotalWordCount > 4096 ||
      group.SubTables.empty()) {
    return false;
  }
  struct Interval {
    uint64_t Start = 0;
    uint64_t End = 0;
  };
  std::vector<Interval> intervals;
  intervals.reserve(group.SubTables.size());
  for (const CxxVTableSubTableEntry &sub : group.SubTables) {
    const uint64_t leadingCount =
        static_cast<uint64_t>(sub.LeadingOffsetWords.size());
    if (leadingCount > sub.HeaderWordIndex) {
      return false;
    }
    bool overflow = false;
    const uint64_t expectedAddressPoint =
        checkedAdd(sub.HeaderWordIndex, 2, overflow);
    if (overflow || expectedAddressPoint != sub.AddressPointWordIndex) {
      return false;
    }
    if (sub.AddressPointWordIndex >= group.TotalWordCount) {
      return false;
    }
    const uint64_t addressPointEnd =
        checkedAdd(sub.AddressPointWordIndex,
                   static_cast<uint64_t>(sub.Slots.size()), overflow);
    if (overflow || addressPointEnd > group.TotalWordCount) {
      return false;
    }
    std::vector<bool> seenSlotIndices(sub.Slots.size(), false);
    for (const CxxVTableSlotEntry &slot : sub.Slots) {
      if (slot.Index >= sub.Slots.size()) {
        return false;
      }
      if (seenSlotIndices[slot.Index]) {
        return false;
      }
      seenSlotIndices[slot.Index] = true;
      if (slot.TargetKind == CxxVTableSlotTargetKind::InternalFunction) {
        llvm::Function *target =
            slot.TargetName.empty() ? nullptr
                                    : Module.getFunction(slot.TargetName);
        if (target == nullptr && slot.TargetAddress == 0) {
          return false;
        }
      }
    }
    intervals.push_back(
        Interval{sub.HeaderWordIndex - leadingCount, addressPointEnd});
  }
  std::sort(intervals.begin(), intervals.end(),
            [](const Interval &lhs, const Interval &rhs) {
              return lhs.Start < rhs.Start ||
                     (lhs.Start == rhs.Start && lhs.End < rhs.End);
            });
  for (size_t index = 1; index < intervals.size(); ++index) {
    if (intervals[index].Start < intervals[index - 1].End) {
      return false;
    }
  }
  return true;
}

llvm::Constant *
RodataMaterializer::getOrCreateVTableAddressPoint(uint64_t va) {
  auto cached = VTableAddressPointsByVA.find(va);
  if (cached != VTableAddressPointsByVA.end()) {
    return cached->second;
  }
  auto resolved = Resolver.findCxxVTableByAddressPoint(va);
  if (!resolved.has_value()) {
    return nullptr;
  }
  const CxxVTableGroupEntry *group =
      Resolver.cxxVTableGroup(resolved->GroupIndex);
  if (group == nullptr ||
      resolved->SubTableIndex >= group->SubTables.size() ||
      !validateVTableGroup(*group)) {
    return nullptr;
  }
  const CxxVTableSubTableEntry &subTable =
      group->SubTables[resolved->SubTableIndex];

  llvm::LLVMContext &context = Module.getContext();
  llvm::PointerType *ptrTy = llvm::PointerType::get(context, 0);
  const uint64_t wordCount = group->TotalWordCount;
  llvm::ArrayType *arrayTy = llvm::ArrayType::get(ptrTy, wordCount);
  llvm::Type *structFields[] = {arrayTy};
  llvm::StructType *structTy = llvm::StructType::get(
      context, llvm::ArrayRef<llvm::Type *>(structFields, 1));
  llvm::GlobalVariable *global = nullptr;
  auto existingGlobal =
      VTableGlobalsByGroupIndex.find(resolved->GroupIndex);
  if (existingGlobal != VTableGlobalsByGroupIndex.end()) {
    global = existingGlobal->second;
  } else {
    const unsigned pointerBits = Resolver.pointerByteSize() * 8;
    llvm::IntegerType *intPtrTy = llvm::Type::getIntNTy(context, pointerBits);
    llvm::Constant *nullPtr = llvm::ConstantPointerNull::get(ptrTy);
    std::vector<llvm::Constant *> words(wordCount, nullPtr);
    auto encodePointerWord = [&](int64_t value) -> llvm::Constant * {
      if (value == 0) {
        return nullPtr;
      }
      return llvm::ConstantExpr::getIntToPtr(
          llvm::ConstantInt::get(intPtrTy,
                                 static_cast<uint64_t>(value)),
          ptrTy);
    };
    auto encodeAddressWord = [&](uint64_t value) -> llvm::Constant * {
      if (value == 0) {
        return nullPtr;
      }
      return llvm::ConstantExpr::getIntToPtr(
          llvm::ConstantInt::get(intPtrTy, value), ptrTy);
    };

    for (const CxxVTableSubTableEntry &sub : group->SubTables) {
      const uint64_t leadingCount =
          static_cast<uint64_t>(sub.LeadingOffsetWords.size());
      const uint64_t leadingStart = sub.HeaderWordIndex - leadingCount;
      for (uint64_t index = 0; index < leadingCount; ++index) {
        words[leadingStart + index] =
            encodePointerWord(sub.LeadingOffsetWords[index]);
      }
      words[sub.HeaderWordIndex] = encodePointerWord(sub.OffsetToTop);
      if (sub.HasRtti) {
        words[sub.HeaderWordIndex + 1] = getOrCreateTypeInfoConstant(sub);
      }
      for (const CxxVTableSlotEntry &slot : sub.Slots) {
        const uint64_t wordIndex =
            sub.AddressPointWordIndex + slot.Index;
        llvm::Constant *slotValue = nullPtr;
        switch (slot.TargetKind) {
        case CxxVTableSlotTargetKind::InternalFunction: {
          llvm::Function *target = nullptr;
          if (!slot.TargetName.empty()) {
            target = Module.getFunction(slot.TargetName);
          }
          if (target != nullptr) {
            slotValue = target;
          } else {
            slotValue = encodeAddressWord(slot.TargetAddress);
          }
          break;
        }
        case CxxVTableSlotTargetKind::PureVirtual: {
          const std::string targetName =
              slot.TargetName.empty() ? std::string("__cxa_pure_virtual")
                                      : slot.TargetName;
          llvm::Value *existing = Module.getNamedValue(targetName);
          if (auto *function =
                  llvm::dyn_cast_or_null<llvm::Function>(existing)) {
            slotValue = function;
          } else if (existing == nullptr) {
            slotValue = llvm::Function::Create(
                llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                        /*isVarArg=*/false),
                llvm::GlobalValue::ExternalLinkage, targetName, Module);
          } else if (slot.TargetAddress != 0) {
            slotValue = encodeAddressWord(slot.TargetAddress);
          } else {
            slotValue = llvm::cast<llvm::Constant>(existing);
          }
          break;
        }
        case CxxVTableSlotTargetKind::ExternalFunction:
        case CxxVTableSlotTargetKind::PltStub: {
          if (!slot.TargetName.empty()) {
            llvm::Value *existing = Module.getNamedValue(slot.TargetName);
            if (auto *function =
                    llvm::dyn_cast_or_null<llvm::Function>(existing)) {
              slotValue = function;
            } else if (existing == nullptr) {
              slotValue = llvm::Function::Create(
                  llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                          /*isVarArg=*/true),
                  llvm::GlobalValue::ExternalLinkage, slot.TargetName, Module);
            } else if (slot.TargetAddress != 0) {
              slotValue = encodeAddressWord(slot.TargetAddress);
            } else {
              slotValue = llvm::cast<llvm::Constant>(existing);
            }
          } else if (slot.TargetAddress != 0) {
            slotValue = encodeAddressWord(slot.TargetAddress);
          } else {
            const std::string syntheticName = uniqueModuleValueName(
                "notdec.vtable.ext." + hexAddress(group->HeaderAddress) +
                "." + std::to_string(wordIndex));
            slotValue = llvm::Function::Create(
                llvm::FunctionType::get(llvm::Type::getVoidTy(context),
                                        /*isVarArg=*/true),
                llvm::GlobalValue::ExternalLinkage, syntheticName, Module);
          }
          break;
        }
        case CxxVTableSlotTargetKind::Unresolved:
          slotValue = encodeAddressWord(slot.TargetAddress);
          break;
        }
        words[wordIndex] = slotValue;
      }
    }

    llvm::Constant *arrayInit = llvm::ConstantArray::get(arrayTy, words);
    llvm::Constant *structFields[] = {arrayInit};
    llvm::Constant *initializer = llvm::ConstantStruct::get(
        structTy, llvm::ArrayRef<llvm::Constant *>(structFields, 1));
    const std::string base =
        "notdec.vtable." + hexAddress(group->HeaderAddress);
    const std::string name = uniqueModuleValueName(base);
    global = new llvm::GlobalVariable(
        Module, structTy, /*isConstant=*/true,
        llvm::GlobalValue::InternalLinkage, initializer, name);
    global->setAlignment(llvm::Align(Resolver.pointerByteSize()));
    VTableGlobalsByGroupIndex[resolved->GroupIndex] = global;
    ++Summary.VTableGlobalsCreated;
  }

  llvm::Constant *zero =
      llvm::ConstantInt::get(llvm::Type::getInt32Ty(context), 0);
  llvm::Constant *addressPointIndex =
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context),
                             subTable.AddressPointWordIndex);
  llvm::Constant *indices[] = {zero, zero, addressPointIndex};
  llvm::Constant *addressPoint = llvm::ConstantExpr::getInBoundsGetElementPtr(
      structTy, global, llvm::ArrayRef<llvm::Constant *>(indices, 3));
  VTableAddressPointsByVA[va] = addressPoint;
  return addressPoint;
}

llvm::Constant *
RodataMaterializer::materializeIntToPtr(llvm::Value *pointerValue,
                                        unsigned pointerBits, bool &usedData,
                                        bool &usedVTable) {
  usedData = false;
  usedVTable = false;
  if (pointerValue == nullptr || !pointerValue->getType()->isPointerTy() ||
      pointerValue->getType()->getPointerAddressSpace() != 0) {
    return nullptr;
  }
  auto *pointerUser = llvm::dyn_cast<llvm::User>(pointerValue);
  if (pointerUser == nullptr || pointerUser->getNumOperands() != 1) {
    return nullptr;
  }
  auto *address =
      llvm::dyn_cast<llvm::ConstantInt>(pointerUser->getOperand(0));
  if (address == nullptr || address->getBitWidth() != pointerBits) {
    return nullptr;
  }
  const uint64_t va = address->getZExtValue();
  if (VTableMaterializationEnabled) {
    if (llvm::Constant *addressPoint = getOrCreateVTableAddressPoint(va)) {
      usedVTable = true;
      return addressPoint;
    }
  }
  // Never materialize bytes that belong to a known vtable as an ordinary
  // string/data global: that would create a second symbol for the same VA and
  // break vtable pointer identity.
  if (VTableMaterializationEnabled && Resolver.isCxxVTableAddress(va)) {
    ++Summary.SkippedAmbiguousData;
    return nullptr;
  }
  const llvm::DataLayout &dataLayout = Module.getDataLayout();

  PointerUseExtent extent;
  llvm::SmallPtrSet<const llvm::Value *, 16> visited;
  analyzePointerUses(pointerValue, dataLayout, /*baseOffset=*/0, /*depth=*/0,
                     visited, extent);

  if (Options.MaterializeStrings) {
    auto stringBytes =
        decodeCStringAt(Resolver, va, Options.MaxStringBytes);
    if (stringBytes.has_value() && !extent.HasOverflow &&
        !extent.HasDynamicPointerArithmetic && !extent.HasUnknownOffset &&
        extent.MaxEnd <= stringBytes->size()) {
      getOrCreateStringGlobal(va, *stringBytes);
      return GlobalsByVA.at(va).Global;
    }
  }

  if (Options.MaterializeDirectData && !extent.HasUnknownUse &&
      !extent.HasOverflow && extent.HasKnownAccess && extent.MaxEnd != 0 &&
      extent.MaxEnd <= Options.MaxDataBytes) {
    auto bytes = Resolver.readImmutableDataPrefix(va, extent.MaxEnd);
    if (!bytes.has_value() || bytes->size() < extent.MaxEnd) {
      ++Summary.SkippedAmbiguousData;
      return nullptr;
    }
    getOrCreateDataGlobal(
        va, llvm::ArrayRef<uint8_t>(bytes->data(), extent.MaxEnd));
    usedData = true;
    return GlobalsByVA.at(va).Global;
  }

  ++Summary.SkippedAmbiguousData;
  return nullptr;
}

void RodataMaterializer::collectIntToPtrExprs(
    llvm::Constant *constant,
    llvm::SmallPtrSetImpl<llvm::Constant *> &visited,
    llvm::SmallVectorImpl<llvm::ConstantExpr *> &expressions) {
  if (constant == nullptr || !visited.insert(constant).second) {
    return;
  }
  if (auto *expr = llvm::dyn_cast<llvm::ConstantExpr>(constant)) {
    if (expr->getOpcode() == llvm::Instruction::IntToPtr) {
      expressions.push_back(expr);
    }
    for (llvm::Value *operand : expr->operands()) {
      if (auto *constantOperand = llvm::dyn_cast<llvm::Constant>(operand)) {
        collectIntToPtrExprs(constantOperand, visited, expressions);
      }
    }
    return;
  }
  if (auto *aggregate = llvm::dyn_cast<llvm::ConstantAggregate>(constant)) {
    for (llvm::Value *operand : aggregate->operands()) {
      if (auto *constantOperand = llvm::dyn_cast<llvm::Constant>(operand)) {
        collectIntToPtrExprs(constantOperand, visited, expressions);
      }
    }
  }
}

void RodataMaterializer::scanFunction(
    llvm::Function &function, unsigned pointerBits,
    llvm::SmallPtrSetImpl<llvm::Constant *> &visitedConstants,
    std::vector<OperandRewrite> &operandRewrites,
    std::vector<IntToPtrRewrite> &instRewrites) {
  llvm::SmallVector<llvm::ConstantExpr *, 16> intToPtrExprs;

  auto collectOperands = [&](llvm::Instruction &instruction) {
    for (llvm::Use &use : instruction.operands()) {
      if (auto *constant = llvm::dyn_cast<llvm::Constant>(use.get())) {
        collectIntToPtrExprs(constant, visitedConstants, intToPtrExprs);
      }
    }
  };

  auto tryStringReplacement = [&](llvm::Value *value,
                                  unsigned &bitWidth,
                                  bool allowNarrowAddress = false,
                                  bool allowEmptyString = false)
      -> std::optional<uint64_t> {
    if (!Options.MaterializeStrings) {
      return std::nullopt;
    }
    auto *integer = llvm::dyn_cast<llvm::ConstantInt>(value);
    if (integer == nullptr) {
      return std::nullopt;
    }
    const unsigned width = integer->getBitWidth();
    const bool matchesPointerWidth = width == pointerBits;
    const bool matchesNarrowAddress =
        allowNarrowAddress && pointerBits == 64 && width == 32;
    if (!matchesPointerWidth && !matchesNarrowAddress) {
      return std::nullopt;
    }
    const uint64_t va = integer->getZExtValue();
    if (VTableMaterializationEnabled && Resolver.isCxxVTableAddress(va)) {
      return std::nullopt;
    }
    auto stringBytes =
        decodeCStringAt(Resolver, va, Options.MaxStringBytes);
    if (!stringBytes.has_value() && allowEmptyString &&
        matchesPointerWidth) {
      stringBytes = decodeSharedEmptyCStringAt(Resolver, va);
    }
    if (!stringBytes.has_value()) {
      return std::nullopt;
    }
    getOrCreateStringGlobal(va, *stringBytes);
    bitWidth = width;
    return va;
  };

  auto tryVTableReplacement = [&](llvm::Value *value, unsigned &bitWidth,
                                  bool allowNarrowAddress = false)
      -> std::optional<uint64_t> {
    if (!VTableMaterializationEnabled) {
      return std::nullopt;
    }
    auto *integer = llvm::dyn_cast<llvm::ConstantInt>(value);
    if (integer == nullptr) {
      return std::nullopt;
    }
    const unsigned width = integer->getBitWidth();
    const bool matchesPointerWidth = width == pointerBits;
    const bool matchesNarrowAddress =
        allowNarrowAddress && pointerBits == 64 && width == 32;
    if (!matchesPointerWidth && !matchesNarrowAddress) {
      return std::nullopt;
    }
    const uint64_t va = integer->getZExtValue();
    if (getOrCreateVTableAddressPoint(va) == nullptr) {
      return std::nullopt;
    }
    bitWidth = width;
    return va;
  };

  auto isPointerAddressContext = [&](const llvm::Value *value) {
    if (pointerBits == 64) {
      return isAddressContextOn64Bit(value);
    }
    if (pointerBits == 32) {
      return isAddressContextOn32Bit(value);
    }
    return false;
  };

  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction)) {
      bool usedData = false;
      bool usedVTable = false;
      if (materializeIntToPtr(intToPtr, pointerBits, usedData, usedVTable) !=
          nullptr) {
        instRewrites.push_back(IntToPtrRewrite{
            intToPtr,
            llvm::cast<llvm::ConstantInt>(intToPtr->getOperand(0))
                ->getZExtValue(),
            usedVTable});
        ++Summary.IntToPtrRewritten;
        if (usedData) {
          ++Summary.IntToPtrDataRewritten;
        }
        if (usedVTable) {
          ++Summary.VTableAddressPointsRewritten;
        }
      }
      continue;
    }

    collectOperands(instruction);

    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(&instruction)) {
      if (pointerBits == 64 && zext->getType()->isIntegerTy(64) &&
          isAddressContextOn64Bit(zext)) {
        unsigned bitWidth = 0;
        if (std::optional<uint64_t> vtableVA = tryVTableReplacement(
                zext->getOperand(0), bitWidth,
                /*allowNarrowAddress=*/true)) {
          operandRewrites.push_back(OperandRewrite{
              zext, OperandKind::ZExtOperand, 0, *vtableVA, bitWidth,
              /*IsVTableAddressPoint=*/true});
          ++Summary.VTableAddressPointsRewritten;
        } else if (std::optional<uint64_t> va = tryStringReplacement(
                       zext->getOperand(0), bitWidth,
                       /*allowNarrowAddress=*/true)) {
          operandRewrites.push_back(OperandRewrite{
              zext, OperandKind::ZExtOperand, 0, *va, bitWidth});
          ++Summary.OtherOperandStringsRewritten;
        }
      }
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (call->isInlineAsm()) {
        continue;
      }
      for (unsigned index = 0; index < call->arg_size(); ++index) {
        unsigned bitWidth = 0;
        if (std::optional<uint64_t> vtableVA = tryVTableReplacement(
                call->getArgOperand(index), bitWidth)) {
          operandRewrites.push_back(OperandRewrite{
              call, OperandKind::CallArg, index, *vtableVA, bitWidth,
              /*IsVTableAddressPoint=*/true});
          ++Summary.VTableAddressPointsRewritten;
        } else if (std::optional<uint64_t> va = tryStringReplacement(
                       call->getArgOperand(index), bitWidth,
                       /*allowNarrowAddress=*/false,
                       /*allowEmptyString=*/true)) {
          operandRewrites.push_back(
              OperandRewrite{call, OperandKind::CallArg, index, *va, bitWidth});
          ++Summary.CallArgumentStringsRewritten;
        }
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      unsigned bitWidth = 0;
      if (std::optional<uint64_t> vtableVA =
              tryVTableReplacement(store->getValueOperand(), bitWidth)) {
        operandRewrites.push_back(OperandRewrite{
            store, OperandKind::StoreValue, 0, *vtableVA, bitWidth,
            /*IsVTableAddressPoint=*/true});
        ++Summary.VTableAddressPointsRewritten;
      } else if (std::optional<uint64_t> va =
                     tryStringReplacement(store->getValueOperand(),
                                          bitWidth)) {
        operandRewrites.push_back(OperandRewrite{store,
                                                 OperandKind::StoreValue, 0,
                                                 *va, bitWidth});
        ++Summary.OtherOperandStringsRewritten;
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(&instruction)) {
      if (isPointerAddressContext(select)) {
        const bool allowNarrowAddress =
            pointerBits == 64 && select->getType()->isIntegerTy(32);
        unsigned bitWidth = 0;
        if (std::optional<uint64_t> vtableVA = tryVTableReplacement(
                select->getTrueValue(), bitWidth, allowNarrowAddress)) {
          operandRewrites.push_back(OperandRewrite{
              select, OperandKind::SelectTrue, 0, *vtableVA, bitWidth,
              /*IsVTableAddressPoint=*/true});
          ++Summary.VTableAddressPointsRewritten;
        } else if (std::optional<uint64_t> va =
                       tryStringReplacement(select->getTrueValue(), bitWidth,
                                            allowNarrowAddress)) {
          operandRewrites.push_back(OperandRewrite{
              select, OperandKind::SelectTrue, 0, *va, bitWidth});
          ++Summary.OtherOperandStringsRewritten;
        }
        bitWidth = 0;
        if (std::optional<uint64_t> vtableVA = tryVTableReplacement(
                select->getFalseValue(), bitWidth, allowNarrowAddress)) {
          operandRewrites.push_back(OperandRewrite{
              select, OperandKind::SelectFalse, 0, *vtableVA, bitWidth,
              /*IsVTableAddressPoint=*/true});
          ++Summary.VTableAddressPointsRewritten;
        } else if (std::optional<uint64_t> va =
                       tryStringReplacement(select->getFalseValue(), bitWidth,
                                            allowNarrowAddress)) {
          operandRewrites.push_back(OperandRewrite{
              select, OperandKind::SelectFalse, 0, *va, bitWidth});
          ++Summary.OtherOperandStringsRewritten;
        }
      }
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&instruction)) {
      if (isPointerAddressContext(phi)) {
        const bool allowNarrowAddress =
            pointerBits == 64 && phi->getType()->isIntegerTy(32);
        for (unsigned index = 0; index < phi->getNumIncomingValues();
             ++index) {
          unsigned bitWidth = 0;
          if (std::optional<uint64_t> vtableVA = tryVTableReplacement(
                  phi->getIncomingValue(index), bitWidth,
                  allowNarrowAddress)) {
            operandRewrites.push_back(OperandRewrite{
                phi, OperandKind::PhiIncoming, index, *vtableVA, bitWidth,
                /*IsVTableAddressPoint=*/true});
            ++Summary.VTableAddressPointsRewritten;
          } else if (std::optional<uint64_t> va = tryStringReplacement(
                         phi->getIncomingValue(index), bitWidth,
                         allowNarrowAddress)) {
            operandRewrites.push_back(OperandRewrite{
                phi, OperandKind::PhiIncoming, index, *va, bitWidth});
            ++Summary.OtherOperandStringsRewritten;
          }
        }
      }
      continue;
    }
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&instruction)) {
      if (llvm::Value *returnValue = ret->getReturnValue()) {
        unsigned bitWidth = 0;
        if (std::optional<uint64_t> vtableVA =
                tryVTableReplacement(returnValue, bitWidth)) {
          operandRewrites.push_back(OperandRewrite{
              ret, OperandKind::ReturnValue, 0, *vtableVA, bitWidth,
              /*IsVTableAddressPoint=*/true});
          ++Summary.VTableAddressPointsRewritten;
        } else if (std::optional<uint64_t> va =
                       tryStringReplacement(returnValue, bitWidth)) {
          operandRewrites.push_back(OperandRewrite{
              ret, OperandKind::ReturnValue, 0, *va, bitWidth});
          ++Summary.OtherOperandStringsRewritten;
        }
      }
    }
  }

  for (llvm::ConstantExpr *expr : intToPtrExprs) {
    bool usedData = false;
    bool usedVTable = false;
    if (materializeIntToPtr(expr, pointerBits, usedData, usedVTable) !=
        nullptr) {
      MaterializedExprVAs.push_back(MaterializedExprVA{
          expr,
          llvm::cast<llvm::ConstantInt>(expr->getOperand(0))->getZExtValue(),
          usedVTable});
      ++Summary.ConstantExprIntToPtrRewritten;
      if (usedData) {
        ++Summary.IntToPtrDataRewritten;
      }
      if (usedVTable) {
        ++Summary.VTableAddressPointsRewritten;
      }
    }
  }
}

llvm::Constant *RodataMaterializer::replaceMaterializedIntToPtrs(
    llvm::Constant *constant,
    const std::map<llvm::ConstantExpr *, llvm::Constant *> &replacements) {
  if (auto *expr = llvm::dyn_cast<llvm::ConstantExpr>(constant)) {
    auto replaced = replacements.find(expr);
    if (replaced != replacements.end()) {
      return replaced->second;
    }
  }
  if (!llvm::isa<llvm::ConstantExpr>(constant) &&
      !llvm::isa<llvm::ConstantAggregate>(constant)) {
    return constant;
  }
  llvm::SmallVector<llvm::Constant *, 8> newOperands;
  bool changed = false;
  newOperands.reserve(constant->getNumOperands());
  for (llvm::Value *operand : constant->operands()) {
    auto *constantOperand = llvm::dyn_cast<llvm::Constant>(operand);
    if (constantOperand == nullptr) {
      newOperands.push_back(nullptr);
      continue;
    }
    llvm::Constant *replacement =
        replaceMaterializedIntToPtrs(constantOperand, replacements);
    changed |= replacement != constantOperand;
    newOperands.push_back(replacement);
  }
  if (!changed) {
    return constant;
  }
  if (auto *expr = llvm::dyn_cast<llvm::ConstantExpr>(constant)) {
    return expr->getWithOperands(newOperands);
  }
  if (auto *array = llvm::dyn_cast<llvm::ConstantArray>(constant)) {
    return llvm::ConstantArray::get(array->getType(), newOperands);
  }
  if (auto *aggregate = llvm::dyn_cast<llvm::ConstantStruct>(constant)) {
    return llvm::ConstantStruct::get(aggregate->getType(), newOperands);
  }
  if (llvm::isa<llvm::ConstantVector>(constant)) {
    return llvm::ConstantVector::get(newOperands);
  }
  return constant;
}

void clearDownstreamZExtNonNeg(llvm::Instruction *root);

void RodataMaterializer::rewriteConstantExprOperands(
    const std::vector<llvm::Function *> &scannedFunctions) {
  if (MaterializedExprVAs.empty()) {
    return;
  }
  std::map<llvm::ConstantExpr *, llvm::Constant *> replacements;
  for (const MaterializedExprVA &record : MaterializedExprVAs) {
    if (record.IsVTableAddressPoint) {
      auto found = VTableAddressPointsByVA.find(record.VA);
      if (found != VTableAddressPointsByVA.end()) {
        replacements.emplace(record.Expression, found->second);
      }
      continue;
    }
    auto found = GlobalsByVA.find(record.VA);
    if (found != GlobalsByVA.end()) {
      replacements.emplace(record.Expression, found->second.Global);
    }
  }
  if (replacements.empty()) {
    return;
  }
  for (llvm::Function *function : scannedFunctions) {
    for (llvm::Instruction &instruction : llvm::instructions(*function)) {
      bool modified = false;
      for (llvm::Use &use : instruction.operands()) {
        auto *constant = llvm::dyn_cast<llvm::Constant>(use.get());
        if (constant == nullptr) {
          continue;
        }
        llvm::Constant *replacement =
            replaceMaterializedIntToPtrs(constant, replacements);
        if (replacement != nullptr && replacement != constant) {
          use.set(replacement);
          modified = true;
        }
      }
      if (!modified) {
        continue;
      }
      if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(&instruction)) {
        zext->setNonNeg(false);
      }
      if (instruction.getType()->isIntegerTy()) {
        clearDownstreamZExtNonNeg(&instruction);
      }
    }
  }
}

// Rewriting a narrow PHI/select incoming edge or arm to `ptrtoint @.str to i32`
// may produce a negative 32-bit integer (bit 31 set).  Any downstream `zext`
// reachable through narrow PHI/select forwarding must therefore drop `nneg`,
// otherwise the zero extension becomes poison for such addresses.
void clearDownstreamZExtNonNeg(llvm::Instruction *root) {
  if (root == nullptr) {
    return;
  }
  llvm::SmallVector<llvm::Value *, 8> worklist;
  llvm::SmallPtrSet<llvm::Value *, 16> visited;
  worklist.push_back(root);
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    if (!visited.insert(value).second) {
      continue;
    }
    for (llvm::Use &use : value->uses()) {
      llvm::User *user = use.getUser();
      if (user == nullptr) {
        continue;
      }
      if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(user)) {
        if (zext->getOperand(0) == value) {
          zext->setNonNeg(false);
        }
        continue;
      }
      if (auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
        if (phi->getType() == value->getType()) {
          worklist.push_back(phi);
        }
        continue;
      }
      if (auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
        if (select->getType() == value->getType() &&
            select->getCondition() != value) {
          worklist.push_back(select);
        }
        continue;
      }
    }
  }
}

void applyOperandRewrite(const OperandRewrite &rewrite,
                         llvm::Constant *replacement) {
  llvm::Instruction *instruction = rewrite.Instruction;
  switch (rewrite.Kind) {
  case OperandKind::CallArg:
    llvm::cast<llvm::CallBase>(instruction)
        ->setArgOperand(rewrite.Index, replacement);
    break;
  case OperandKind::StoreValue:
    instruction->setOperand(0, replacement);
    break;
  case OperandKind::SelectTrue:
    llvm::cast<llvm::SelectInst>(instruction)->setTrueValue(replacement);
    clearDownstreamZExtNonNeg(instruction);
    break;
  case OperandKind::SelectFalse:
    llvm::cast<llvm::SelectInst>(instruction)->setFalseValue(replacement);
    clearDownstreamZExtNonNeg(instruction);
    break;
  case OperandKind::PhiIncoming:
    llvm::cast<llvm::PHINode>(instruction)
        ->setIncomingValue(rewrite.Index, replacement);
    clearDownstreamZExtNonNeg(instruction);
    break;
  case OperandKind::ReturnValue:
    instruction->setOperand(0, replacement);
    break;
  case OperandKind::ZExtOperand:
    instruction->setOperand(0, replacement);
    llvm::cast<llvm::ZExtInst>(instruction)->setNonNeg(false);
    break;
  }
}

NativeRodataMaterializeSummary RodataMaterializer::run() {
  const unsigned pointerBits = Resolver.pointerByteSize() * 8;
  if (Resolver.pointerByteSize() != 4 && Resolver.pointerByteSize() != 8) {
    return Summary;
  }
  VTableMaterializationEnabled =
      Options.MaterializeVTables && !Resolver.cxxVTableGroups().empty();
  // The builder derives word width and pointer encodings from the resolver.
  // If the module has a non-empty DataLayout that disagrees, emitting vtable
  // globals would create mistyped pointer constants; skip vtable
  // materialization while keeping string/data materialization behavior.
  if (VTableMaterializationEnabled && !Module.getDataLayoutStr().empty() &&
      Module.getDataLayout().getPointerSize() != Resolver.pointerByteSize()) {
    VTableMaterializationEnabled = false;
  }

  std::vector<OperandRewrite> operandRewrites;
  std::vector<IntToPtrRewrite> instRewrites;
  std::vector<llvm::Function *> scannedFunctions;
  llvm::SmallPtrSet<llvm::Constant *, 32> visitedConstants;

  for (llvm::Function &function : Module) {
    if (function.isDeclaration() ||
        function.hasMetadata("notdec.override")) {
      continue;
    }
    if (Options.SkipFunctions != nullptr &&
        Options.SkipFunctions->count(function.getName().str()) != 0) {
      continue;
    }
    scannedFunctions.push_back(&function);
  }
  // Scanning can declare external functions for vtable slots, so collect the
  // function list before mutating the module.
  for (llvm::Function *function : scannedFunctions) {
    scanFunction(*function, pointerBits, visitedConstants, operandRewrites,
                 instRewrites);
  }

  rewriteConstantExprOperands(scannedFunctions);
  for (const IntToPtrRewrite &rewrite : instRewrites) {
    llvm::Constant *replacement = nullptr;
    if (rewrite.IsVTableAddressPoint) {
      auto found = VTableAddressPointsByVA.find(rewrite.VA);
      if (found != VTableAddressPointsByVA.end()) {
        replacement = found->second;
      }
    } else {
      auto found = GlobalsByVA.find(rewrite.VA);
      if (found != GlobalsByVA.end()) {
        replacement = found->second.Global;
      }
    }
    if (replacement == nullptr ||
        rewrite.Instruction->getParent() == nullptr) {
      continue;
    }
    rewrite.Instruction->replaceAllUsesWith(replacement);
    rewrite.Instruction->eraseFromParent();
  }

  llvm::LLVMContext &context = Module.getContext();
  for (const OperandRewrite &rewrite : operandRewrites) {
    llvm::Constant *pointer = nullptr;
    if (rewrite.IsVTableAddressPoint) {
      auto found = VTableAddressPointsByVA.find(rewrite.VA);
      if (found == VTableAddressPointsByVA.end()) {
        continue;
      }
      pointer = found->second;
    } else {
      auto found = GlobalsByVA.find(rewrite.VA);
      if (found == GlobalsByVA.end()) {
        continue;
      }
      pointer = found->second.Global;
    }
    llvm::IntegerType *type =
        llvm::Type::getIntNTy(context, rewrite.BitWidth);
    llvm::Constant *replacement =
        llvm::ConstantExpr::getPtrToInt(pointer, type);
    applyOperandRewrite(rewrite, replacement);
  }
  return Summary;
}

} // namespace

NativeRodataMaterializeSummary
runNativeRodataMaterialize(llvm::Module &module,
                           const NativeRodataMaterializeOptions &options) {
  if (options.Resolver == nullptr || options.Resolver->pointerByteSize() == 0) {
    return {};
  }
  RodataMaterializer materializer(module, options);
  return materializer.run();
}

void printNativeRodataMaterializeSummary(
    const NativeRodataMaterializeSummary &summary, llvm::raw_ostream &os) {
  os << "Native rodata materialize: inttoptr=" << summary.IntToPtrRewritten
     << " constexpr_inttoptr=" << summary.ConstantExprIntToPtrRewritten
     << " call_strings=" << summary.CallArgumentStringsRewritten
     << " other_strings=" << summary.OtherOperandStringsRewritten
     << " string_globals=" << summary.StringGlobalsCreated
     << " data_globals=" << summary.DataGlobalsCreated
     << " data_upgraded=" << summary.DataGlobalsUpgraded
     << " inttoptr_data=" << summary.IntToPtrDataRewritten
     << " skipped_ambiguous=" << summary.SkippedAmbiguousData
     << " vtable_globals=" << summary.VTableGlobalsCreated
     << " vtable_refs=" << summary.VTableAddressPointsRewritten << '\n';
}

} // namespace notdec::bin2llvm
