#include "notdec-bin2llvm/core/RegisterStorage.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"

#include "llvm/IR/Constants.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"

#include <algorithm>
#include <cctype>
#include <sstream>

namespace notdec::bin2llvm {
namespace {

unsigned bitWidth(uint32_t byteSize) {
  return byteSize == 0 ? 1 : byteSize * 8;
}

std::string sanitizeName(const std::string &name) {
  std::string result;
  result.reserve(name.size());
  for (char ch : name) {
    unsigned char uch = static_cast<unsigned char>(ch);
    if (std::isalnum(uch) || ch == '_' || ch == '$' || ch == '.') {
      result.push_back(ch);
    } else {
      result.push_back('_');
    }
  }
  if (result.empty()) {
    return "";
  }
  if (std::isdigit(static_cast<unsigned char>(result.front()))) {
    result.insert(result.begin(), '_');
  }
  return result;
}

std::string fallbackName(const std::string &space, uint64_t offset,
                         uint32_t size) {
  std::ostringstream os;
  os << "notdec_reg_" << sanitizeName(space) << '_' << std::hex << offset << '_'
     << std::dec << size;
  return os.str();
}

bool overlaps(uint64_t lhsOffset, uint32_t lhsSize, uint64_t rhsOffset,
              uint32_t rhsSize) {
  uint64_t lhsEnd = lhsOffset + lhsSize;
  uint64_t rhsEnd = rhsOffset + rhsSize;
  return lhsOffset < rhsEnd && rhsOffset < lhsEnd;
}

} // namespace

RegisterStorage::RegisterStorage(llvm::LLVMContext &context,
                                 llvm::Module &module,
                                 std::vector<RegisterInfo> registers,
                                 bool isBigEndian)
    : Context(context), Module(module), IsBigEndian(isBigEndian) {
  registers.erase(std::remove_if(registers.begin(), registers.end(),
                                 [](const RegisterInfo &reg) {
                                   return reg.Space.empty() || reg.Size == 0;
                                 }),
                  registers.end());
  std::sort(registers.begin(), registers.end(),
            [](const RegisterInfo &lhs, const RegisterInfo &rhs) {
              if (lhs.Space != rhs.Space) {
                return lhs.Space < rhs.Space;
              }
              if (lhs.Offset != rhs.Offset) {
                return lhs.Offset < rhs.Offset;
              }
              return lhs.Size > rhs.Size;
            });

  for (const RegisterInfo &reg : registers) {
    bool merged = false;
    for (RegisterUnit &unit : Units) {
      if (unit.Space != reg.Space ||
          !overlaps(unit.Offset, unit.Size, reg.Offset, reg.Size)) {
        continue;
      }
      uint64_t end = std::max(unit.Offset + unit.Size, reg.Offset + reg.Size);
      unit.Offset = std::min(unit.Offset, reg.Offset);
      unit.Size = static_cast<uint32_t>(end - unit.Offset);
      merged = true;
      break;
    }
    if (!merged) {
      Units.push_back(RegisterUnit{reg.Space, reg.Offset, reg.Size, reg.Name});
    }
  }

  for (RegisterUnit &unit : Units) {
    for (const RegisterInfo &reg : registers) {
      if (reg.Space == unit.Space && reg.Offset == unit.Offset &&
          reg.Size == unit.Size && !reg.Name.empty()) {
        unit.Name = reg.Name;
        break;
      }
    }
    if (unit.Name.empty()) {
      unit.Name = fallbackName(unit.Space, unit.Offset, unit.Size);
    }
  }
}

bool RegisterStorage::hasRegister(const RegisterAccess &access) const {
  return unitFor(access) != nullptr;
}

RegisterStorage::RegisterUnit *
RegisterStorage::unitFor(const RegisterAccess &access) {
  return const_cast<RegisterUnit *>(
      static_cast<const RegisterStorage *>(this)->unitFor(access));
}

const RegisterStorage::RegisterUnit *
RegisterStorage::unitFor(const RegisterAccess &access) const {
  for (const RegisterUnit &unit : Units) {
    if (unit.Space == access.Space && unit.Offset <= access.Offset &&
        access.Offset + access.Size <= unit.Offset + unit.Size) {
      return &unit;
    }
  }
  return nullptr;
}

llvm::GlobalVariable *RegisterStorage::globalFor(RegisterUnit &unit) {
  if (unit.Global != nullptr) {
    return unit.Global;
  }

  std::string baseName = sanitizeName(unit.Name);
  if (baseName.empty()) {
    baseName = fallbackName(unit.Space, unit.Offset, unit.Size);
  }
  auto *type = llvm::IntegerType::get(Context, bitWidth(unit.Size));
  std::string name = baseName;
  unsigned index = 1;
  while (llvm::Value *existing = Module.getNamedValue(name)) {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(existing);
    if (global != nullptr && global->getValueType() == type) {
      unit.Global = global;
      return unit.Global;
    }
    name = baseName + "." + std::to_string(index++);
  }

  unit.Global = new llvm::GlobalVariable(
      Module, type, false, llvm::GlobalValue::ExternalLinkage, nullptr, name);

  llvm::Metadata *metadata[] = {
      llvm::MDString::get(Context, "space=" + unit.Space),
      llvm::MDString::get(Context, "offset=" + std::to_string(unit.Offset)),
      llvm::MDString::get(Context, "size=" + std::to_string(unit.Size)),
      llvm::MDString::get(Context, "name=" + unit.Name),
  };
  unit.Global->setMetadata("notdec.register",
                           llvm::MDNode::get(Context, metadata));
  return unit.Global;
}

uint64_t RegisterStorage::bitOffset(const RegisterUnit &unit,
                                    const RegisterAccess &access) const {
  uint64_t relative = access.Offset - unit.Offset;
  if (IsBigEndian) {
    relative = unit.Size - relative - access.Size;
  }
  return relative * 8;
}

void RegisterStorage::addAccessMetadata(llvm::Value *instruction,
                                        RegisterUnit &unit,
                                        const RegisterAccess &access,
                                        bool isFloatWrite) {
  auto *inst = llvm::dyn_cast<llvm::Instruction>(instruction);
  if (inst == nullptr) {
    return;
  }
  (void)access;
  // 节点内容只由 unit 决定（access 不参与；MDNode 本身是 uniqued 的），所以同一个
  // unit 只构造一次，之后直接复用。
  if (unit.AccessMetadata == nullptr) {
    llvm::Metadata *metadata[] = {
        llvm::MDString::get(Context, "base=" + unit.Name),
        llvm::MDString::get(Context, "space=" + unit.Space),
        llvm::MDString::get(Context, "offset=" + std::to_string(unit.Offset)),
        llvm::MDString::get(Context, "size=" + std::to_string(unit.Size)),
        llvm::MDString::get(Context, "name=" + unit.Name),
    };
    unit.AccessMetadata = llvm::MDNode::get(Context, metadata);
  }
  inst->setMetadata("notdec.register.access", unit.AccessMetadata);
  if (isFloatWrite) {
    if (FloatWriteMetadata == nullptr) {
      FloatWriteMetadata =
          llvm::MDNode::get(Context, llvm::MDString::get(Context, "1"));
    }
    inst->setMetadata("notdec.register.float_write", FloatWriteMetadata);
  }
}

bool RegisterStorage::shouldCacheRange(const RegisterUnit &unit) {
  llvm::StringRef name(unit.Name);
  // x87 窗口（ST0..ST7）走 notdec.x87.* 的 push/pop/peek/poke 模型，前向会把
  // 窗口内部记账当成普通值；段基址是环境提供的常量，不需要前向。
  if (name.size() == 3 && name.starts_with("ST") && name[2] >= '0' &&
      name[2] <= '7') {
    return false;
  }
  if (name == "FS_OFFSET" || name == "GS_OFFSET") {
    return false;
  }
  // 栈/帧指针有专门的分析（NativeStackFrameRewrite / NativeStackAddressAnalysis
  // 依赖 `load @RSP` / `load @RBP` 的形态），这里不动它们。
  if (name == "RSP" || name == "RBP") {
    return false;
  }
  return true;
}

llvm::Value *RegisterStorage::lookupCachedRange(llvm::IRBuilderBase &builder,
                                                llvm::GlobalVariable *global,
                                                uint64_t bitOffset,
                                                unsigned bitWidth) {
  auto it = CachedRanges.find(global);
  if (it == CachedRanges.end() || bitWidth == 0) {
    return nullptr;
  }
  const uint64_t end = bitOffset + bitWidth;
  const CachedRange *best = nullptr;
  for (const CachedRange &entry : it->second) {
    if (entry.Value == nullptr || entry.BitOffset > bitOffset ||
        entry.BitWidth == 0) {
      continue;
    }
    if (end > entry.BitOffset + entry.BitWidth) {
      continue;
    }
    // 缓存只有块内作用域，但插入点仍可能落在记录值之前（后处理 / 内部 p-code
    // 块 / 重排）。前向值必须支配使用点，否则生出非法 IR（"Instruction does
    // not dominate all uses"），这里保守放弃。
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(entry.Value)) {
      llvm::BasicBlock *insertBlock = builder.GetInsertBlock();
      if (inst->getParent() != insertBlock) {
        continue;
      }
      auto insertPt = builder.GetInsertPoint();
      if (insertPt != insertBlock->end() && !inst->comesBefore(&*insertPt)) {
        continue;
      }
    }
    // 同一起点的精确匹配优先（32 位写之后再写 64 位时，低位读直接拿到 32 位
    // 那份值，不会绕成 trunc(zext(...))）；否则取覆盖它的最窄条目。
    if (entry.BitOffset == bitOffset && entry.BitWidth == bitWidth) {
      return entry.Value;
    }
    if (best == nullptr || entry.BitWidth < best->BitWidth) {
      best = &entry;
    }
  }
  if (best == nullptr) {
    return nullptr;
  }
  llvm::Value *value = best->Value;
  unsigned shift = static_cast<unsigned>(bitOffset - best->BitOffset);
  if (shift != 0) {
    value = builder.CreateLShr(
        value, llvm::ConstantInt::get(value->getType(), shift));
  }
  llvm::Type *targetType = llvm::IntegerType::get(Context, bitWidth);
  if (value->getType() != targetType) {
    value = builder.CreateTrunc(value, targetType);
  }
  return value;
}

void RegisterStorage::recordCachedRange(llvm::GlobalVariable *global,
                                        uint64_t bitOffset, unsigned bitWidth,
                                        llvm::Value *value) {
  if (global == nullptr || value == nullptr || bitWidth == 0) {
    return;
  }
  std::vector<CachedRange> &entries = CachedRanges[global];
  // 新写覆盖的位段让旧条目失效。保守做法：任何重叠的旧条目整条删掉（不拆分），
  // 于是"写 [0:8) 之后读 [0:32)"自然不会命中，退回寄存器读。例外是同起点、
  // 且新值就是它 zext 出来的旧条目：这份窄值仍然成立（32 位写 + zext 零扩展
  // 的常见形态），保留它可以让随后的 32 位读不必绕 trunc。
  const uint64_t end = bitOffset + bitWidth;
  llvm::Value *extended = nullptr;
  if (auto *extend = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    extended = extend->getOperand(0);
  }
  entries.erase(std::remove_if(entries.begin(), entries.end(),
                               [&](const CachedRange &entry) {
                                 const uint64_t entryEnd =
                                     entry.BitOffset + entry.BitWidth;
                                 if (!(entry.BitOffset < end &&
                                       bitOffset < entryEnd)) {
                                   return false;
                                 }
                                 if (entry.BitOffset == bitOffset &&
                                     entry.Value == extended) {
                                   return false;
                                 }
                                 return true;
                               }),
                entries.end());
  entries.push_back(CachedRange{bitOffset, bitWidth, value});
}

void RegisterStorage::clearCachedRanges() { CachedRanges.clear(); }

void RegisterStorage::setRangeCacheEnabled(bool enabled) {
  RangeCacheEnabled = enabled;
  if (!enabled) {
    CachedRanges.clear();
  }
}

llvm::Value *RegisterStorage::read(llvm::IRBuilderBase &builder,
                                   const RegisterAccess &access,
                                   bool *forwarded) {
  RegisterUnit *unit = unitFor(access);
  if (unit == nullptr) {
    return nullptr;
  }
  if (forwarded != nullptr) {
    *forwarded = false;
  }

  llvm::GlobalVariable *global = globalFor(*unit);
  const bool fullUnit =
      unit->Offset == access.Offset && unit->Size == access.Size;
  const uint32_t width = bitWidth(access.Size);
  const uint64_t offset = fullUnit ? 0 : bitOffset(*unit, access);
  // 本块内写过这个位段：直接前向写入值，不发寄存器读。p-code 里"写完目的
  // varnode 再读它算 flag"（Sleigh 的 SF/ZF/PF 就是这种形状）因此不再产生
  // 原始汇编里根本不存在的 global 读。
  if (RangeCacheEnabled && shouldCacheRange(*unit)) {
    if (llvm::Value *cached =
            lookupCachedRange(builder, global, offset, width)) {
      if (forwarded != nullptr) {
        *forwarded = true;
      }
      return cached;
    }
  }

  if (fullUnit) {
    llvm::Value *value = builder.CreateLoad(global->getValueType(), global,
                                            access.Name.value_or(""));
    addAccessMetadata(value, *unit, access, false);
    if (RangeCacheEnabled && shouldCacheRange(*unit)) {
      // 记下读到的值：同一块内后续对同一/更窄位段的读直接复用，不会因为
      // 别的寄存器被写（旧的"任一写就清空整张读缓存"）而重复发读。
      recordCachedRange(global, 0, width, value);
    }
    return value;
  }

  auto *targetType = llvm::IntegerType::get(Context, width);
  auto *globalType = llvm::cast<llvm::IntegerType>(global->getValueType());
  llvm::Function *partialRead = getOrInsertNativeRegisterPartialRead(
      Module, global->getType(), targetType, globalType->getBitWidth(),
      targetType->getBitWidth());
  llvm::CallInst *call = builder.CreateCall(
      partialRead,
      {global, llvm::ConstantInt::get(llvm::Type::getInt64Ty(Context), offset)},
      access.Name.value_or(""));
  addAccessMetadata(call, *unit, access, false);
  if (RangeCacheEnabled && shouldCacheRange(*unit)) {
    recordCachedRange(global, offset, width, call);
  }
  return call;
}

void RegisterStorage::write(llvm::IRBuilderBase &builder,
                            const RegisterAccess &access, llvm::Value *value,
                            bool isFloatWrite) {
  RegisterUnit *unit = unitFor(access);
  if (unit == nullptr) {
    return;
  }

  llvm::GlobalVariable *global = globalFor(*unit);
  auto *globalType = llvm::cast<llvm::IntegerType>(global->getValueType());
  const bool cacheRange = RangeCacheEnabled && shouldCacheRange(*unit) &&
                          bitWidth(access.Size) <= globalType->getBitWidth();
  if (unit->Offset == access.Offset && unit->Size == access.Size) {
    llvm::Value *resized = builder.CreateZExtOrTrunc(value, globalType);
    llvm::Value *store = builder.CreateStore(resized, global);
    addAccessMetadata(store, *unit, access, isFloatWrite);
    if (cacheRange) {
      recordCachedRange(global, 0, globalType->getBitWidth(), resized);
    }
    return;
  }

  uint64_t shift = bitOffset(*unit, access);
  uint32_t writeWidth = bitWidth(access.Size);
  llvm::Type *writeType = llvm::IntegerType::get(Context, writeWidth);
  llvm::Value *partialValue = builder.CreateZExtOrTrunc(value, writeType);
  llvm::Function *partialWrite = getOrInsertNativeRegisterPartialWrite(
      Module, global->getType(), partialValue->getType(),
      globalType->getBitWidth(), writeWidth);
  llvm::CallInst *call = builder.CreateCall(
      partialWrite,
      {global, partialValue,
       llvm::ConstantInt::get(llvm::Type::getInt64Ty(Context), shift)});
  addAccessMetadata(call, *unit, access, isFloatWrite);
  if (cacheRange) {
    recordCachedRange(global, shift, writeWidth, partialValue);
  }
}

} // namespace notdec::bin2llvm
