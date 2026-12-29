#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"

namespace notdec::bin2llvm {

namespace {

struct AArch64VectorRegisterName {
  char Prefix;
  llvm::StringRef Digits;
};

// AArch64 向量寄存器视图：单字母前缀 z/q/d/s/h/b/v 后跟 1-2 位数字且
// 编号在 0..31。拒绝前导零与非数字后缀，绝不误伤 sp/x0/w0 等寄存器名。
std::optional<AArch64VectorRegisterName>
parseAArch64VectorRegisterName(llvm::StringRef name) {
  if (name.size() < 2 || name.size() > 3) {
    return std::nullopt;
  }
  switch (name[0]) {
  case 'z':
  case 'q':
  case 'd':
  case 's':
  case 'h':
  case 'b':
  case 'v':
    break;
  default:
    return std::nullopt;
  }
  llvm::StringRef digits = name.drop_front(1);
  if (digits.empty() || digits.size() > 2 ||
      (digits.size() > 1 && digits[0] == '0')) {
    return std::nullopt;
  }
  unsigned index = 0;
  for (char ch : digits) {
    if (ch < '0' || ch > '9') {
      return std::nullopt;
    }
    index = index * 10 + static_cast<unsigned>(ch - '0');
  }
  if (index > 31) {
    return std::nullopt;
  }
  return AArch64VectorRegisterName{name[0], digits};
}

} // namespace

std::string typeSuffix(llvm::Type &type) {
  if (auto *integerType = llvm::dyn_cast<llvm::IntegerType>(&type)) {
    return "i" + std::to_string(integerType->getBitWidth());
  }
  return "value";
}

const RegisterUnit *
unitByName(const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
           llvm::StringRef name) {
  for (const auto &[global, unit] : units) {
    (void)global;
    if (unit.Name == name) {
      return &unit;
    }
  }
  return nullptr;
}

bool isVectorRegisterName(llvm::StringRef name) {
  return name.starts_with("XMM") || name.starts_with("YMM") ||
         name.starts_with("ZMM") ||
         parseAArch64VectorRegisterName(name).has_value();
}

const RegisterUnit *resolveRegisterUnitByName(
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::StringRef name) {
  if (const RegisterUnit *unit = unitByName(units, name)) {
    return unit;
  }
  // lifting 只保留最宽的寄存器 global（ZMM0），ABI 里的 XMM0/YMM0 要映射过去。
  for (llvm::StringRef prefix : {llvm::StringRef("XMM"), llvm::StringRef("YMM")}) {
    if (!name.starts_with(prefix)) {
      continue;
    }
    llvm::StringRef rest = name.drop_front(prefix.size());
    size_t digits = 0;
    while (digits < rest.size() && rest[digits] >= '0' && rest[digits] <= '9') {
      ++digits;
    }
    if (digits == 0) {
      continue;
    }
    std::string candidate = ("ZMM" + rest.take_front(digits)).str();
    if (const RegisterUnit *unit = unitByName(units, candidate)) {
      return unit;
    }
  }
  // AArch64 ABI 里的 q/d/s/h/b/v<n> 是提升后最宽 z<n> 寄存器 global 的窄视图。
  if (auto vector = parseAArch64VectorRegisterName(name);
      vector && vector->Prefix != 'z') {
    std::string candidate = ("z" + vector->Digits).str();
    if (const RegisterUnit *unit = unitByName(units, candidate)) {
      return unit;
    }
  }
  return nullptr;
}

unsigned defaultSlotWidth(llvm::StringRef name, const RegisterUnit &unit) {
  if (name.starts_with("XMM")) {
    return 128;
  }
  if (name.starts_with("YMM")) {
    return 256;
  }
  if (name.starts_with("ZMM")) {
    return 512;
  }
  if (auto vector = parseAArch64VectorRegisterName(name)) {
    switch (vector->Prefix) {
    case 'q':
    case 'v':
      return 128;
    case 'd':
      return 64;
    case 's':
      return 32;
    case 'h':
      return 16;
    case 'b':
      return 8;
    case 'z':
      return 256;
    }
  }
  return static_cast<unsigned>(unit.Size * 8);
}

// 从 bit 0 开始的标量整数 ABI 槽的自然宽度包络。ABI 参数/返回通道从 bit 0
// 起算，位级被观察集合可能只是里面的稀疏子集（`and %rdi, 0x600` 只观察
// bits 9..10，`and %edx, 9` 只观察 bits 0/3）。槽宽必须覆盖最高被观察位，
// 圆整到 ABI 自然宽度，才能被 Phase 1 的 call_in 证据完整承载；否则会退回
// 整寄存器 i64，对只发出 [0:32) call_in 的调用点制造 arg.gap_read。
static unsigned naturalAbiWidth(unsigned high, unsigned registerBits) {
  if (registerBits == 0) {
    return 0;
  }
  // 1/2/4 位的标志位寄存器本身就是自然宽度，不要扩成 i8。
  if (registerBits < 8) {
    return registerBits;
  }
  for (unsigned width : {8u, 16u, 32u, 64u, 128u}) {
    if (width >= high && width <= registerBits) {
      return width;
    }
  }
  return registerBits;
}

static llvm::APInt naturalAbiEnvelope(const llvm::APInt &mask,
                                      unsigned registerBits) {
  if (registerBits == 0 || mask.getBitWidth() == 0 || mask.isZero()) {
    return mask;
  }
  llvm::APInt trimmed = mask.zextOrTrunc(registerBits);
  unsigned width = naturalAbiWidth(trimmed.getActiveBits(), registerBits);
  if (width == 0) {
    return trimmed;
  }
  return llvm::APInt::getLowBitsSet(registerBits, width);
}

// 是否允许把稀疏/中段掩码按自然 ABI 宽度从 bit 0 包络。宽于 64 位的槽只
// 在最高被观察位不超过 128 位时应用（128 位是表内最大自然宽度；更宽的
// 向量位段保持原有整寄存器范围行为，避免把 256 位位段扩成 i512）。
static bool shouldApplyNaturalAbiEnvelope(const llvm::APInt &mask,
                                          unsigned registerBits) {
  if (registerBits <= 64) {
    return true;
  }
  if (registerBits == 0 || mask.getBitWidth() == 0 || mask.isZero()) {
    return false;
  }
  return mask.zextOrTrunc(registerBits).getActiveBits() <= 128;
}

// 用户显式声明的返回槽（`returns: [{"register": ..., "width": ...}]`）。
std::optional<NativeSignatureSlot> explicitRegisterSlot(
    const NativeRegisterSlotSpec &spec,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::Module &module) {
  const RegisterUnit *unit = resolveRegisterUnitByName(units, spec.Register);
  if (unit == nullptr) {
    return std::nullopt;
  }
  unsigned unitBits = static_cast<unsigned>(unit->Size * 8);
  unsigned width = spec.Width != 0 ? spec.Width : defaultSlotWidth(spec.Register, *unit);
  if (width == 0 || width > unitBits) {
    width = unitBits;
  }
  if (width == 0) {
    return std::nullopt;
  }
  NativeSignatureSlot slot;
  slot.Kind = isVectorRegisterName(spec.Register) ||
                      isVectorRegisterName(unit->Name)
                  ? NativeSignatureSlotKind::FloatRegister
                  : NativeSignatureSlotKind::IntegerRegister;
  slot.Unit = unit;
  slot.AbiName = spec.Register;
  slot.OffsetBits = 0;
  slot.SizeBits = width;
  slot.LlvmType = llvm::IntegerType::get(module.getContext(), width);
  return slot;
}

llvm::Type *llvmTypeForKnownValue(llvm::Module &module,
                                  NativeExternalPrototype::ValueType type) {
  llvm::LLVMContext &context = module.getContext();
  switch (type) {
  case NativeExternalPrototype::ValueType::I8:
    return llvm::Type::getInt8Ty(context);
  case NativeExternalPrototype::ValueType::I32:
    return llvm::Type::getInt32Ty(context);
  case NativeExternalPrototype::ValueType::I64:
    return llvm::Type::getInt64Ty(context);
  case NativeExternalPrototype::ValueType::PointerSized:
    return llvm::IntegerType::get(
        context, module.getDataLayout().getPointerSizeInBits());
  case NativeExternalPrototype::ValueType::Float:
    return llvm::Type::getFloatTy(context);
  case NativeExternalPrototype::ValueType::Double:
    return llvm::Type::getDoubleTy(context);
  case NativeExternalPrototype::ValueType::LongDouble:
    return llvm::Type::getX86_FP80Ty(context);
  case NativeExternalPrototype::ValueType::Vector128:
    return llvm::IntegerType::get(context, 128);
  }
  return llvm::Type::getInt64Ty(context);
}

bool isFloatKnownValue(NativeExternalPrototype::ValueType type) {
  return type == NativeExternalPrototype::ValueType::Float ||
         type == NativeExternalPrototype::ValueType::Double ||
         type == NativeExternalPrototype::ValueType::Vector128;
}

NativeSignatureSlot integerSignatureSlot(const RegisterUnit &unit) {
  NativeSignatureSlot slot;
  slot.Kind = NativeSignatureSlotKind::IntegerRegister;
  slot.Unit = &unit;
  slot.AbiName = unit.Name;
  slot.SizeBits = unit.Global->getValueType()->getScalarSizeInBits();
  slot.LlvmType = unit.Global->getValueType();
  return slot;
}

std::optional<NativeSignatureSlot>
integerSlotForSingleLiveRange(const RegisterUnit &unit,
                                const llvm::APInt &liveMask) {
  if (liveMask.getBitWidth() == 0 || liveMask.isZero()) {
    return std::nullopt;
  }
  auto *registerType =
      llvm::dyn_cast<llvm::IntegerType>(unit.Global->getValueType());
  if (registerType == nullptr) {
    return std::nullopt;
  }
  unsigned registerBits = registerType->getBitWidth();
  llvm::APInt trimmed = liveMask.zextOrTrunc(registerBits);
  unsigned start = 0;
  while (start < registerBits && !trimmed[start]) {
    ++start;
  }
  unsigned end = start;
  while (end < registerBits && trimmed[end]) {
    ++end;
  }
  if (start == end) {
    return std::nullopt;
  }
  for (unsigned bit = end; bit < registerBits; ++bit) {
    if (trimmed[bit]) {
      return std::nullopt;
    }
  }

  NativeSignatureSlot slot;
  slot.Kind = NativeSignatureSlotKind::IntegerRegister;
  slot.Unit = &unit;
  slot.AbiName = unit.Name;
  slot.OffsetBits = start;
  slot.SizeBits = end - start;
  slot.LlvmType =
      llvm::IntegerType::get(unit.Global->getContext(), slot.SizeBits);
  return slot;
}

std::optional<NativeSignatureSlot> signatureSlotFromAbi(
    const AbiFacts::RegisterSlot &abiSlot,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::Type *llvmType, NativeSignatureSlotKind kind) {
  const RegisterUnit *unit = unitByName(units, abiSlot.UnitName);
  if (unit == nullptr) {
    return std::nullopt;
  }
  NativeSignatureSlot slot;
  slot.Kind = kind;
  slot.Unit = unit;
  slot.AbiName = abiSlot.AbiName;
  slot.MetaType = abiSlot.MetaType;
  slot.OffsetBits = abiSlot.OffsetBits;
  slot.SizeBits = abiSlot.SizeBits;
  slot.LlvmType = llvmType;
  if (slot.LlvmType == nullptr) {
    slot.LlvmType = unit->Global->getValueType();
  }
  if (kind == NativeSignatureSlotKind::FloatRegister) {
    slot.SizeBits = slot.LlvmType->getScalarSizeInBits();
  }
  return slot;
}

// 局部 SSA 的 planned range 与外部 vararg 输入去重按 ABI 寄存器槽宽建立参数
// 槽；32 位及以上的整数参数保留整寄存器槽宽，最终接口重建阶段再按 llvmType
// 收窄观察位宽（见 gatherExternalShapes）。亚字宽类型（I8）立即收窄。
static void narrowSubWordIntegerParamSlot(NativeSignatureSlot &slot) {
  if (slot.Kind != NativeSignatureSlotKind::IntegerRegister ||
      slot.Unit == nullptr || slot.LlvmType == nullptr ||
      !slot.LlvmType->isIntegerTy() ||
      slot.LlvmType->getIntegerBitWidth() >= 32) {
    return;
  }
  slot.SizeBits = std::min<uint64_t>(slot.SizeBits,
                                     slot.LlvmType->getIntegerBitWidth());
}

uint64_t stackSlotStep(uint32_t sizeBytes, uint32_t alignBytes) {
  if (alignBytes == 0) {
    return sizeBytes;
  }
  uint64_t rounded =
      ((static_cast<uint64_t>(sizeBytes) + alignBytes - 1) / alignBytes) *
      alignBytes;
  return std::max<uint64_t>(rounded, alignBytes);
}

std::optional<NativeSignatureSlot>
signatureStackSlotFromAbi(const AbiFacts::StackSlot &abiSlot,
                          unsigned stackIndex, llvm::Type *llvmType,
                          NativeSignatureSlotKind kind) {
  if (llvmType == nullptr || !llvmType->isSized() || abiSlot.MaxSize == 0) {
    return std::nullopt;
  }
  uint32_t sizeBytes =
      static_cast<uint32_t>((llvmType->getScalarSizeInBits() + 7) / 8);
  if (sizeBytes == 0) {
    return std::nullopt;
  }
  if (abiSlot.MinSize != 0 && sizeBytes < abiSlot.MinSize) {
    sizeBytes = abiSlot.MinSize;
  }
  if (sizeBytes > abiSlot.MaxSize) {
    return std::nullopt;
  }
  uint64_t relative = stackIndex * stackSlotStep(sizeBytes, abiSlot.Align);
  if (relative > abiSlot.MaxSize || sizeBytes > abiSlot.MaxSize - relative) {
    return std::nullopt;
  }
  NativeSignatureSlot slot;
  slot.Kind = kind;
  slot.AbiName = abiSlot.Space + "+" + std::to_string(abiSlot.Offset);
  slot.MetaType = abiSlot.MetaType;
  slot.StackSpace = abiSlot.Space;
  slot.StackOffset = abiSlot.Offset + relative;
  slot.StackSize = sizeBytes;
  slot.StackAlign = abiSlot.Align;
  slot.OffsetBits = 0;
  slot.SizeBits = sizeBytes * 8;
  slot.LlvmType = llvmType;
  return slot;
}

llvm::Type *slotType(const NativeSignatureSlot &slot) {
  return slot.LlvmType != nullptr ? slot.LlvmType
                                  : slot.Unit->Global->getValueType();
}

llvm::Type *singleReturnType(const SignatureShape &shape) {
  if (shape.Returns.empty()) {
    return nullptr;
  }
  return slotType(shape.Returns.front());
}

llvm::Type *returnTypeForShape(llvm::LLVMContext &context,
                               const SignatureShape &shape) {
  if (shape.Returns.empty()) {
    return llvm::Type::getVoidTy(context);
  }
  if (shape.Returns.size() == 1) {
    return singleReturnType(shape);
  }
  std::vector<llvm::Type *> fields;
  fields.reserve(shape.Returns.size());
  for (const NativeSignatureSlot &slot : shape.Returns) {
    fields.push_back(slotType(slot));
  }
  return llvm::StructType::get(context, fields);
}

llvm::FunctionType *functionTypeForShape(llvm::LLVMContext &context,
                                         const SignatureShape &shape) {
  std::vector<llvm::Type *> params;
  params.reserve(shape.Params.size());
  for (const NativeSignatureSlot &slot : shape.Params) {
    params.push_back(slotType(slot));
  }
  return llvm::FunctionType::get(returnTypeForShape(context, shape), params,
                                 shape.VarArg);
}

bool isFloatAbiOutputUnit(const AbiFacts &abi, llvm::StringRef name) {
  return std::any_of(abi.FloatOutputsInOrder.begin(),
                     abi.FloatOutputsInOrder.end(),
                     [&](const AbiFacts::RegisterSlot &slot) {
                       return slot.UnitName == name;
                     });
}

const AbiFacts::RegisterSlot *floatAbiInputSlotForUnit(const AbiFacts &abi,
                                                       llvm::StringRef name) {
  auto it =
      std::find_if(abi.FloatInputsInOrder.begin(), abi.FloatInputsInOrder.end(),
                   [&](const AbiFacts::RegisterSlot &slot) {
                     return slot.UnitName == name;
                   });
  return it == abi.FloatInputsInOrder.end() ? nullptr : &*it;
}

const AbiFacts::RegisterSlot *floatAbiOutputSlotForUnit(const AbiFacts &abi,
                                                        llvm::StringRef name) {
  auto it = std::find_if(abi.FloatOutputsInOrder.begin(),
                         abi.FloatOutputsInOrder.end(),
                         [&](const AbiFacts::RegisterSlot &slot) {
                           return slot.UnitName == name;
                         });
  return it == abi.FloatOutputsInOrder.end() ? nullptr : &*it;
}

llvm::APInt fullMaskForSlot(unsigned registerBits,
                            const AbiFacts::RegisterSlot &slot) {
  if (registerBits == 0 || slot.SizeBits == 0 ||
      slot.OffsetBits >= registerBits) {
    return llvm::APInt(registerBits, 0);
  }
  unsigned end = std::min(registerBits, slot.OffsetBits + slot.SizeBits);
  return llvm::APInt::getBitsSet(registerBits, slot.OffsetBits, end);
}

bool liveMaskFitsSlot(const llvm::APInt &liveMask,
                    const AbiFacts::RegisterSlot &slot, unsigned registerBits) {
  if (liveMask.getBitWidth() == 0 || liveMask.isZero()) {
    return false;
  }
  llvm::APInt slotMask = fullMaskForSlot(registerBits, slot);
  llvm::APInt trimmed = liveMask.zextOrTrunc(registerBits);
  return !(trimmed & ~slotMask).getBoolValue();
}

llvm::Type *floatTypeForSizeBits(llvm::LLVMContext &context,
                                 unsigned sizeBits) {
  if (sizeBits <= 32) {
    return llvm::Type::getFloatTy(context);
  }
  if (sizeBits <= 64) {
    return llvm::Type::getDoubleTy(context);
  }
  if (sizeBits <= 80) {
    return llvm::Type::getX86_FP80Ty(context);
  }
  return nullptr;
}

llvm::Type *floatTypeForSlot(llvm::LLVMContext &context,
                             const AbiFacts::RegisterSlot &slot) {
  return floatTypeForSizeBits(context, slot.SizeBits);
}

std::optional<NativeSignatureSlot>
floatSlotForLiveMask(llvm::LLVMContext &context,
                   const AbiFacts::RegisterSlot &abiSlot,
                   const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                   const llvm::APInt &liveMask, bool allowNarrow128) {
  const RegisterUnit *unit = unitByName(units, abiSlot.UnitName);
  if (unit == nullptr) {
    return std::nullopt;
  }
  unsigned registerBits = unit->Global->getValueType()->getScalarSizeInBits();
  if (!liveMaskFitsSlot(liveMask, abiSlot, registerBits)) {
    return std::nullopt;
  }
  // 与 naturalAbiEnvelope 对应：浮点 ABI 槽的最大宽度（如 SysV XMM0_Qa 的
  // 64 位）只是通道容量，不是参数类型。必须按 liveMask 相对槽起点的最高
  // 活跃位收口，否则仅观察低 32 位的 float 会被扩成 double，调用点缺少
  // [32:64) 的 call_in 时只能补 ZMM0.arg.gap_read。只对 <=64 位的 IEEE
  // 标量槽生效；128 位槽只有 allowNarrow128=true（返回槽）才按 <=64 位
  // 活跃掩码收口，参数槽保持原宽，避免改变 AArch64 q/v 参数接口。ST0 的
  // 80 位 x86_fp80 与观察到 bit 63 的 double 保持原宽。
  unsigned slotBits = abiSlot.SizeBits;
  if (!isX87StackRegisterName(abiSlot.UnitName) &&
      (slotBits <= 64 || (allowNarrow128 && slotBits == 128))) {
    llvm::APInt trimmed = liveMask.zextOrTrunc(registerBits);
    llvm::APInt relative = abiSlot.OffsetBits == 0
                               ? trimmed
                               : trimmed.lshr(abiSlot.OffsetBits);
    unsigned activeBits = relative.getActiveBits();
    if (activeBits != 0 && activeBits <= 64 && activeBits < slotBits) {
      slotBits = activeBits;
    }
  }
  llvm::Type *type = floatTypeForSizeBits(context, slotBits);
  if (type == nullptr) {
    return std::nullopt;
  }
  return signatureSlotFromAbi(abiSlot, units, type,
                              NativeSignatureSlotKind::FloatRegister);
}

const RegisterUnit *
stackPointerUnit(const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                 const AbiFacts &abi) {
  if (abi.StackPointer.empty()) {
    return nullptr;
  }
  for (const auto &[global, unit] : units) {
    (void)global;
    if (unit.Name == abi.StackPointer) {
      return &unit;
    }
  }
  return nullptr;
}

std::optional<NativeSignatureSlot>
stackInputSlotForLoad(llvm::LoadInst &load,
                      const NativeStackAddressAnalysis &stackAddresses,
                      const AbiFacts &abi) {
  if (abi.StackInputsInOrder.empty() || !load.getType()->isSized()) {
    return std::nullopt;
  }
  std::optional<NativeStackAddress> address =
      stackAddresses.addressForPointer(load.getPointerOperand());
  if (!address || address->Kind != NativeStackAddressKind::EntryStackPointer ||
      address->Offset < 0) {
    return std::nullopt;
  }
  uint64_t offset = static_cast<uint64_t>(address->Offset);
  uint32_t sizeBytes =
      static_cast<uint32_t>((load.getType()->getScalarSizeInBits() + 7) / 8);
  if (sizeBytes == 0) {
    return std::nullopt;
  }
  for (const AbiFacts::StackSlot &abiSlot : abi.StackInputsInOrder) {
    if (offset < abiSlot.Offset || sizeBytes < abiSlot.MinSize ||
        sizeBytes > abiSlot.MaxSize) {
      continue;
    }
    uint64_t relative = offset - abiSlot.Offset;
    if (relative > abiSlot.MaxSize || sizeBytes > abiSlot.MaxSize - relative) {
      continue;
    }
    if (abiSlot.Align != 0 && relative % abiSlot.Align != 0) {
      continue;
    }
    NativeSignatureSlot slot;
    slot.Kind = NativeSignatureSlotKind::IntegerStack;
    slot.AbiName = abiSlot.Space + "+" + std::to_string(offset);
    slot.MetaType = abiSlot.MetaType;
    slot.StackSpace = abiSlot.Space;
    slot.StackOffset = offset;
    slot.StackSize = sizeBytes;
    slot.StackAlign = abiSlot.Align;
    slot.OffsetBits = 0;
    slot.SizeBits = sizeBytes * 8;
    slot.LlvmType = load.getType();
    return slot;
  }
  return std::nullopt;
}

void appendInternalStackParams(
    SignatureShape &shape, llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi) {
  const RegisterUnit *stackPointer = stackPointerUnit(units, abi);
  if (stackPointer == nullptr) {
    return;
  }
  NativeStackAddressAnalysis stackAddresses(function, stackPointer->Global,
                                            abi.StackPointer);
  // 按 StackOffset 分组：同一偏移的 i8 + i32 读是同一个 ABI 栈槽的不同
  // 宽度访问，必须合并成单个最宽形参。按 (offset, sizeBits) 建键会生成
  // stack+8.arg / stack+8.arg1 两个重叠形参，调用点无法同时绑定。
  std::map<uint64_t, NativeSignatureSlot> stackSlots;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr || load->use_empty()) {
      continue;
    }
    std::optional<NativeSignatureSlot> slot =
        stackInputSlotForLoad(*load, stackAddresses, abi);
    if (!slot) {
      continue;
    }
    auto found = stackSlots.find(slot->StackOffset);
    if (found == stackSlots.end()) {
      stackSlots.emplace(slot->StackOffset, *slot);
      continue;
    }
    // 保留最宽槽；等宽时优先整数类型（栈形参按整数字节槽承载）。
    bool wider = found->second.SizeBits < slot->SizeBits;
    bool preferInteger =
        found->second.SizeBits == slot->SizeBits &&
        found->second.LlvmType != nullptr && slot->LlvmType != nullptr &&
        !found->second.LlvmType->isIntegerTy() &&
        slot->LlvmType->isIntegerTy();
    if (wider || preferInteger) {
      found->second = *slot;
    }
  }
  // 同偏移合并之后再做区间归并：完全包含的子槽折叠进外层槽，部分重叠
  // 区间扩张为并集整型槽（见 retained 循环）。callee 对同一段栈对象既读
  // 宽 i128，又读子字段 i64/i32（甚至后者的偏移比宽槽更靠后）时，必须由
  // rewriteStackParamLoads 按相对位偏移提取；否则会生成 stack+8.arg /
  // stack+32.arg 两个重叠形参，调用点无法同时绑定。
  std::vector<NativeSignatureSlot> ordered;
  ordered.reserve(stackSlots.size());
  for (const auto &[offset, slot] : stackSlots) {
    (void)offset;
    ordered.push_back(slot);
  }
  std::sort(ordered.begin(), ordered.end(),
            [](const NativeSignatureSlot &lhs,
               const NativeSignatureSlot &rhs) {
              if (lhs.StackOffset != rhs.StackOffset) {
                return lhs.StackOffset < rhs.StackOffset;
              }
              return lhs.StackSize > rhs.StackSize;
            });
  std::vector<NativeSignatureSlot> retained;
  retained.reserve(ordered.size());
  for (const NativeSignatureSlot &slot : ordered) {
    if (retained.empty()) {
      retained.push_back(slot);
      continue;
    }
    // ordered 已按 (StackOffset asc, StackSize desc) 排序且 retained 区间
    // 互不重叠，所以只有最后一个 retained 能与当前 slot 重叠。
    NativeSignatureSlot &prev = retained.back();
    const uint64_t prevEnd = prev.StackOffset + prev.StackSize;
    const uint64_t slotEnd = slot.StackOffset + slot.StackSize;
    if (slot.StackOffset >= prevEnd) {
      retained.push_back(slot);
      continue;
    }
    // 完全包含在 prev 内：直接丢弃（不再要求两边都是整数类型；宽槽的
    // 提取/local alloca 已能承载 x86_fp80/i80 等子读）。
    if (slotEnd <= prevEnd) {
      continue;
    }
    // 部分重叠：并集不超过 64 字节时把 prev 扩张为整型槽，否则保守保留
    // 原 slot（两个重叠形参），不强行捏造超宽类型。
    uint64_t mergedSize = slotEnd - prev.StackOffset;
    if (mergedSize <= 64) {
      prev.Kind = NativeSignatureSlotKind::IntegerStack;
      prev.StackSize = static_cast<uint32_t>(mergedSize);
      prev.SizeBits = static_cast<uint32_t>(mergedSize * 8);
      prev.LlvmType = llvm::IntegerType::get(function.getContext(),
                                             prev.SizeBits);
    } else {
      retained.push_back(slot);
    }
  }
  for (const NativeSignatureSlot &slot : retained) {
    shape.Params.push_back(slot);
  }
}

SignatureShape shapeForInternalFunction(
    llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<llvm::Function *, FunctionSummaryFacts> &summaryFacts,
    const AbiFacts &abi, AbiConvention own, bool allowMidRegisterParams) {
  SignatureShape shape;
  auto factsIt = summaryFacts.find(&function);
  if (factsIt == summaryFacts.end()) {
    return shape;
  }

  std::vector<const RegisterUnit *> orderedUnits;
  orderedUnits.reserve(units.size());
  for (const auto &[global, unit] : units) {
    (void)global;
    orderedUnits.push_back(&unit);
  }
  std::sort(orderedUnits.begin(), orderedUnits.end(),
            [](const RegisterUnit *lhs, const RegisterUnit *rhs) {
              if (lhs->Offset != rhs->Offset) {
                return lhs->Offset < rhs->Offset;
              }
              return lhs->Name < rhs->Name;
            });

  const FunctionSummaryFacts &facts = factsIt->second;
  std::set<std::string> addedParamUnits;

  // 变参识别结果（NativeVarArgRewrite 的 !notdec.vararg）：函数体里的手写保存区
  // 已经换成 llvm.va_start，变参寄存器不再是入口参数；签名要带 ...，调用点才能
  // 只传固定参数 + 真正的变参。固定参数仍然由 facts 的 MayUseEntry 决定。
  shape.VarArg = isNativeVarArgFunction(function);

  // Internal native functions can be compiled with interprocedural register
  // allocation, so their real interface is not limited to the external ABI.
  // The register summary decides which registers are real inputs; ABI order
  // decides where those inputs appear in the rewritten LLVM function type.
  auto addParamForUnit = [&](const RegisterUnit &unit,
                             const AbiFacts::RegisterSlot *floatSlot) {
    if (addedParamUnits.count(unit.Name) != 0) {
      return;
    }
    // SysV 不通过 x87 栈传参：ST0/ST1 是窗口内的调用点垃圾值，入口读它们
    // 是 unknown，不能因为 InternalReturnRegisters 里有 ST0 就把它加成参数。
    if (unit.Name == "ST0" || unit.Name == "ST1") {
      return;
    }
    auto regIt = facts.Registers.find(unit.Name);
    if (regIt == facts.Registers.end() || !regIt->second.MayUseEntry) {
      return;
    }
    // 遵守 ABI 的函数：形参只能是 ABI 输入寄存器（facts.Inputs 就是 cspec 标注的
    // 寄存器输入）。接口可改的函数沿用旧集合（ABI 输入 ∪ 返回/unaffected 寄存器），
    // 那本身就是本 pass 自定义的内部约定。
    if (own == AbiConvention::External) {
      if (abi.Inputs.count(unit.Name) == 0) {
        return;
      }
    } else if (abi.InternalParamRegisters.count(unit.Name) == 0 &&
               abi.InternalReturnRegisters.count(unit.Name) == 0 &&
               !isValueCarryingRegisterName(unit.Name)) {
      return;
    }
    // 返回槽里"可能还是入口值"的位（ReturnEntryMask = LiveOut ∩ MayBeEntry ∩
    // MayBeDefined）也必须由形参承载：出口要交回它们，而"没写过的路径"上它们的值
    // 只能从入口来。调用点侧在 Phase 2 活跃性传播中把 callee 入口需要的位拉成
    // 调用点的观察位，值才能从更早的返回槽接上。
    // 两类先不做（沿用 1c 的实验取舍）：浮点返回寄存器、变参函数——调用点侧还答
    // 不出整条向量/被变参占用的槽。
    // 参数宽度以 MayUseEntryMask 为准："入口值在被覆盖前被读过"的位才是
    // 函数真正需要的参数位。不用 LiveInMask：它是反向 liveness 的
    // "入口处有有效值"，包含写保留（partial write 读改写）这类没被语义
    // 读过的位，会把参数宽度撑大。旧产物没有 MayUseEntryMask 时退回
    // LiveInMask，再退到整寄存器；返回槽透传的位并进 paramMask。
    // "返回槽里可能还是入口值"的位要形参承载，这属于自定义约定的一部分：遵守 ABI
    // 的函数不能凭空多出形参，所以只在接口可改的函数上做。
    // 参数侧和返回侧必须用同一个集合：能在返回侧承载值的通用寄存器，也要能从形参
    // 把入口值接进来（否则返回值里"没写过的那条路径"只能寄存器读 global）。
    llvm::APInt returnEntryMask;
    if (own == AbiConvention::Internal &&
        (abi.InternalReturnRegisters.count(unit.Name) != 0 ||
         isValueCarryingRegisterName(unit.Name)) &&
        !shape.VarArg && !isFloatAbiOutputUnit(abi, unit.Name)) {
      returnEntryMask = regIt->second.ReturnEntryMask;
    }
    if (!regIt->second.MayUseEntry &&
        (returnEntryMask.getBitWidth() == 0 || returnEntryMask.isZero())) {
      return;
    }
    llvm::APInt paramMask = regIt->second.MayUseEntryMask;
    if (paramMask.getBitWidth() == 0) {
      paramMask = regIt->second.LiveInMask;
    }
    if (returnEntryMask.getBitWidth() != 0 && !returnEntryMask.isZero()) {
      unsigned width =
          std::max(paramMask.getBitWidth(), returnEntryMask.getBitWidth());
      paramMask = paramMask.getBitWidth() == 0
                      ? returnEntryMask.zextOrTrunc(width)
                      : paramMask.zextOrTrunc(width) |
                            returnEntryMask.zextOrTrunc(width);
    }
    // 入口读只覆盖寄存器中段时（例如 R8 的 bit 8..32：低字节在另一条路径上先被
    // 写过），这不是真正的参数 —— ABI 参数永远从 bit 0 开始，这种读是"部分重读
    // 局部写过的值 + 死 scratch 位"的组合。给它建窄形参（i24 R8.arg）会逼所有
    // 调用点去凑那几位，而调用点的值多半来自 Mixed 调用 → 一连串 unknown。
    // 不建形参：调用点不再要这几位；函数体内那一次入口读退化成寄存器读（partial_read，
    // 保留寄存器/位/位置），不再落成 notdec.unknown —— 一个寄存器读通常比每个调用点
    // 各一个 unknown 划算，而且后续还能把它提成形参/实参。
    //
    // Phase 2 的位级事实要看原始结构效应 RawMayUseEntryMask 判断"中段"：位级
    // EntryDemanded 会因为使用处的 `and` 出现空洞/高位（例如 `and %rdi, 0x600`
    // 只剩 bits 9..10），但原始入口读明确从 bit 0 开始，它是真正的 ABI 参数。
    // 只有原始结构效应本身都不含 bit 0（低位先被局部写覆盖）才是中段假读。
    // sound 模式例外：中段位段也建形参（可能是一条窄 range 槽，掩码有洞时
    // 退回整寄存器槽）。默认模式的取舍见上面的注释。
    unsigned registerBits =
        unit.Global->getValueType()->getScalarSizeInBits();
    llvm::APInt rawParamMask = regIt->second.RawMayUseEntryMask;
    const bool hasRawParamMask = rawParamMask.getBitWidth() != 0;
    if (!allowMidRegisterParams && paramMask.getBitWidth() != 0 &&
        !paramMask.isZero()) {
      if (hasRawParamMask) {
        llvm::APInt raw = rawParamMask.zextOrTrunc(paramMask.getBitWidth());
        const bool rawStartsAtZero =
            raw.isZero() ? paramMask[0] : raw[0];
        if (!rawStartsAtZero) {
          return;
        }
      } else if (paramMask.countr_zero() != 0) {
        return;
      }
      // 从 bit 0 起的接口槽收口到自然 ABI 宽度包络。ABI 通道从 bit 0
      // 起算，稀疏位（0x09）或只有高位被观察（0x600）时都不能退回整寄存器
      // 宽度；128 位向量槽（AArch64 q0/q1 低 128 位、x86 XMM）同样按 128
      // 位收口，否则稀疏掩码会让 integerSlotForSingleLiveRange 失败并退回
      // 整寄存器 i256/ZMM，调用点只能补 gap read。
      if (hasRawParamMask &&
          shouldApplyNaturalAbiEnvelope(paramMask, registerBits)) {
        paramMask = naturalAbiEnvelope(paramMask, registerBits);
      }
    }
    if (floatSlot != nullptr) {
      if (paramMask.getBitWidth() != 0 && !paramMask.isZero()) {
        if (std::optional<NativeSignatureSlot> slot =
                floatSlotForLiveMask(function.getContext(), *floatSlot, units,
                                   paramMask)) {
          shape.Params.push_back(*slot);
        } else if (std::optional<NativeSignatureSlot> rangeSlot =
                       integerSlotForSingleLiveRange(unit, paramMask)) {
          shape.Params.push_back(*rangeSlot);
        } else {
          shape.Params.push_back(integerSignatureSlot(unit));
        }
      } else {
        // MayUseEntry already says the internal function needs an incoming
        // value.  If the mask walker did not recover a float lane mask, use
        // the backing register type rather than leaving an entry global load
        // in the IR.
        shape.Params.push_back(integerSignatureSlot(unit));
      }
    } else if (std::optional<NativeSignatureSlot> rangeSlot =
                   integerSlotForSingleLiveRange(unit, paramMask)) {
      shape.Params.push_back(*rangeSlot);
    } else {
      shape.Params.push_back(integerSignatureSlot(unit));
    }
    addedParamUnits.insert(unit.Name);
  };

  for (const AbiFacts::RegisterSlot &slot : abi.IntegerInputsInOrder) {
    if (const RegisterUnit *unit = unitByName(units, slot.UnitName)) {
      addParamForUnit(*unit, nullptr);
    }
  }
  for (const AbiFacts::RegisterSlot &slot : abi.FloatInputsInOrder) {
    if (const RegisterUnit *unit = unitByName(units, slot.UnitName)) {
      addParamForUnit(*unit, &slot);
    }
  }
  for (const RegisterUnit *unit : orderedUnits) {
    addParamForUnit(*unit, floatAbiInputSlotForUnit(abi, unit->Name));
  }

  appendInternalStackParams(shape, function, units, abi);

  for (const RegisterUnit *unit : orderedUnits) {
    const bool abiReturn = abi.InternalReturnRegisters.count(unit->Name) != 0;
    if (own == AbiConvention::External && !abiReturn) {
      // 遵守 ABI：只有 ABI 输出寄存器能做返回槽。
      continue;
    }
    if (!abiReturn) {
      // 接口可改：caller-saved 的通用寄存器（RCX/R8/R9/…）也能承载返回值——返回值就是
      // 它在调用后真实持有的值，caller-saved 的语义本来就不保证它被保留，所以把它当
      // 额外返回通道是安全的。只放通用寄存器：标志位/段基址/x87 窗口/浮点向量不承载
      // C 语义的值（early 版本把 OF 也当成了返回寄存器）。
      if (!isValueCarryingRegisterName(unit->Name)) {
        continue;
      }
    }
    // Whole-ZMM returns are only safe for lifted void helpers.  If a function
    // already has an LLVM return value, widening it to i512 would overwrite the
    // existing public return shape instead of refining register passing.
    if (!function.getReturnType()->isVoidTy() &&
        isFloatAbiOutputUnit(abi, unit->Name)) {
      continue;
    }
    auto regIt = factsIt->second.Registers.find(unit->Name);
    if (regIt != factsIt->second.Registers.end() && regIt->second.MayBeDefined &&
        regIt->second.LiveOut) {
      // 返回槽只覆盖"真被写过 且 被需要"的位：从不写的位出口值就等于入口值，
      // 调用者自己的调用前值就是答案，塞进返回槽只会逼入口给它找接口值
      // （Arch2.md 第 13 节）。
      llvm::APInt returnMask = intersectBitMasks(
          {regIt->second.LiveOutMask, regIt->second.MayBeDefinedMask});
      if (returnMask.getBitWidth() != 0 && returnMask.isZero()) {
        continue;
      }
      // 返回槽的起点必须在 bit 0，和入口参数用同一条判据：ABI 返回通道永远从
      // bit 0 开始，中段 mask 的"返回槽"实际上是在裁剪一个更宽的定义，调用点
      // 没有东西可填（只能落成 range_return_rewrite_missing_value）。这种位段
      // 留在调用点当寄存器读：值优先级是 接口值 > 寄存器读 > notdec.unknown。
      //
      // Phase 2 的返回位可能因为调用者的 `and` 只观察高位（`and %ret, 0xFF00`）
      // 或稀疏位（0x09）。只要 MayBeDefined 覆盖 bit 0，这个更宽的定义就是
      // 从 bit 0 起的标量返回槽，不能丢弃；按自然 ABI 宽度包络后由调用返回值
      // 承载，也不会退回整寄存器 i64。
      // sound 模式例外：中段返回槽照建，与中段形参一致（Arch2.md §10.2）。
      const AbiFacts::RegisterSlot *floatOutputSlot =
          floatAbiOutputSlotForUnit(abi, unit->Name);
      unsigned returnRegisterBits =
          unit->Global->getValueType()->getScalarSizeInBits();
      llvm::APInt rawReturnEntryMask = regIt->second.RawMayUseEntryMask;
      const bool hasDemandReturnFacts =
          rawReturnEntryMask.getBitWidth() != 0;
      if (!allowMidRegisterParams && returnMask.getBitWidth() != 0 &&
          !returnMask.isZero() && returnMask.countr_zero() != 0) {
        bool definedStartsAtZero = false;
        if (hasDemandReturnFacts && returnRegisterBits <= 64 &&
            floatOutputSlot == nullptr) {
          llvm::APInt defined =
              regIt->second.MayBeDefinedMask.zextOrTrunc(returnRegisterBits);
          definedStartsAtZero = !defined.isZero() && defined[0];
        }
        if (!definedStartsAtZero) {
          continue;
        }
      }
      if (!allowMidRegisterParams && hasDemandReturnFacts &&
          returnMask.getBitWidth() != 0 && !returnMask.isZero() &&
          shouldApplyNaturalAbiEnvelope(returnMask, returnRegisterBits)) {
        returnMask = naturalAbiEnvelope(returnMask, returnRegisterBits);
      }
      if (const AbiFacts::RegisterSlot *slot = floatOutputSlot) {
        if (std::optional<NativeSignatureSlot> floatSlot =
                floatSlotForLiveMask(function.getContext(), *slot, units,
                                   returnMask, /*allowNarrow128=*/true)) {
          shape.Returns.push_back(*floatSlot);
        } else if (function.getReturnType()->isVoidTy() &&
                   returnMask.getBitWidth() != 0 && !returnMask.isZero()) {
          if (std::optional<NativeSignatureSlot> rangeSlot =
                  integerSlotForSingleLiveRange(*unit, returnMask)) {
            shape.Returns.push_back(*rangeSlot);
          } else {
            shape.Returns.push_back(integerSignatureSlot(*unit));
          }
        }
        continue;
      }
      if (std::optional<NativeSignatureSlot> rangeSlot =
              integerSlotForSingleLiveRange(*unit, returnMask)) {
        shape.Returns.push_back(*rangeSlot);
      } else {
        shape.Returns.push_back(integerSignatureSlot(*unit));
      }
    }
  }
  return shape;
}

std::optional<NativeSignatureSlot>
typedParamSlot(NativeExternalPrototype::ValueType type, unsigned &integerIndex,
               unsigned &floatIndex, unsigned &stackIndex,
               const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
               const AbiFacts &abi, llvm::Module &module) {
  llvm::Type *llvmType = llvmTypeForKnownValue(module, type);
  if (type == NativeExternalPrototype::ValueType::LongDouble) {
    // SysV x86 long double is an x87 memory-class argument.  It must bypass
    // the XMM pentries even though its LLVM type is floating-point.
    if (abi.StackInputsInOrder.empty()) {
      return std::nullopt;
    }
    return signatureStackSlotFromAbi(
        abi.StackInputsInOrder.front(), stackIndex++, llvmType,
        NativeSignatureSlotKind::FloatStack);
  }
  // Win64 passes integer and floating-point arguments by position across two
  // independent register files: the Nth integer/float argument shares the Nth
  // slot (RCX/XMM0, RDX/XMM1, R8/XMM2, R9/XMM3), and the 5th and later
  // arguments go to the stack regardless of class.  SysV/i386/AArch64 keep
  // separate integer/float index counters.
  const bool isWin64Abi =
      abi.StackPointer == "RSP" && !abi.IntegerInputsInOrder.empty() &&
      (abi.IntegerInputsInOrder.front().UnitName == "RCX" ||
       abi.IntegerInputsInOrder.front().AbiName == "RCX");
  if (isWin64Abi) {
    const unsigned position = std::max(integerIndex, floatIndex);
    if (position < 4) {
      if (isFloatKnownValue(type)) {
        if (position < abi.FloatInputsInOrder.size()) {
          integerIndex = floatIndex = position + 1;
          return signatureSlotFromAbi(
              abi.FloatInputsInOrder[position], units, llvmType,
              NativeSignatureSlotKind::FloatRegister);
        }
      } else if (position < abi.IntegerInputsInOrder.size()) {
        integerIndex = floatIndex = position + 1;
        return signatureSlotFromAbi(
            abi.IntegerInputsInOrder[position], units, llvmType,
            NativeSignatureSlotKind::IntegerRegister);
      }
    }
    if (!abi.StackInputsInOrder.empty()) {
      integerIndex = floatIndex = position + 1;
      return signatureStackSlotFromAbi(
          abi.StackInputsInOrder.front(), stackIndex++, llvmType,
          NativeSignatureSlotKind::IntegerStack);
    }
    return std::nullopt;
  }
  if (isFloatKnownValue(type)) {
    if (floatIndex < abi.FloatInputsInOrder.size()) {
      return signatureSlotFromAbi(abi.FloatInputsInOrder[floatIndex++], units,
                                  llvmType,
                                  NativeSignatureSlotKind::FloatRegister);
    }
    if (!abi.StackInputsInOrder.empty()) {
      return signatureStackSlotFromAbi(abi.StackInputsInOrder.front(),
                                       stackIndex++, llvmType,
                                       NativeSignatureSlotKind::IntegerStack);
    }
    return std::nullopt;
  }
  if (integerIndex < abi.IntegerInputsInOrder.size()) {
    return signatureSlotFromAbi(abi.IntegerInputsInOrder[integerIndex++], units,
                                llvmType,
                                NativeSignatureSlotKind::IntegerRegister);
  }
  if (!abi.StackInputsInOrder.empty()) {
    return signatureStackSlotFromAbi(abi.StackInputsInOrder.front(),
                                     stackIndex++, llvmType,
                                     NativeSignatureSlotKind::IntegerStack);
  }
  return std::nullopt;
}

std::optional<NativeSignatureSlot> untypedIntegerParamSlot(
    unsigned index, const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, llvm::Module &module) {
  if (index < abi.IntegerInputsInOrder.size()) {
    return signatureSlotFromAbi(abi.IntegerInputsInOrder[index], units, nullptr,
                                NativeSignatureSlotKind::IntegerRegister);
  }
  if (abi.StackInputsInOrder.empty()) {
    return std::nullopt;
  }
  llvm::Type *llvmType = llvmTypeForKnownValue(
      module, NativeExternalPrototype::ValueType::PointerSized);
  return signatureStackSlotFromAbi(
      abi.StackInputsInOrder.front(), index - abi.IntegerInputsInOrder.size(),
      llvmType, NativeSignatureSlotKind::IntegerStack);
}

std::optional<NativeSignatureSlot>
typedReturnSlot(NativeExternalPrototype::ValueType type,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                const AbiFacts &abi, llvm::Module &module) {
  llvm::Type *llvmType = llvmTypeForKnownValue(module, type);
  if (type == NativeExternalPrototype::ValueType::LongDouble) {
    // XMM0 is earlier in the generic float output list.  Select ST0 explicitly
    // so an x87 long double return cannot be mistaken for a double return.
    for (const AbiFacts::RegisterSlot &slot : abi.FloatOutputsInOrder) {
      if (slot.UnitName == "ST0") {
        return signatureSlotFromAbi(slot, units, llvmType,
                                    NativeSignatureSlotKind::FloatRegister);
      }
    }
    // AArch64 AAPCS64 returns IEEE binary128 long double in q0/z0[0:128).
    // Without ST0, use the 128-bit float output slot instead of dropping the
    // return value and leaving a residual z0 register read.
    if (!abi.FloatOutputsInOrder.empty() &&
        abi.FloatOutputsInOrder.front().SizeBits == 128) {
      return signatureSlotFromAbi(
          abi.FloatOutputsInOrder.front(), units,
          llvm::IntegerType::get(module.getContext(), 128),
          NativeSignatureSlotKind::FloatRegister);
    }
    return std::nullopt;
  }
  if (isFloatKnownValue(type)) {
    if (abi.FloatOutputsInOrder.empty()) {
      return std::nullopt;
    }
    return signatureSlotFromAbi(abi.FloatOutputsInOrder.front(), units,
                                llvmType,
                                NativeSignatureSlotKind::FloatRegister);
  }
  if (abi.IntegerOutputsInOrder.empty()) {
    return std::nullopt;
  }
  return signatureSlotFromAbi(abi.IntegerOutputsInOrder.front(), units,
                              llvmType,
                              NativeSignatureSlotKind::IntegerRegister);
}

bool isIntegerAbiOutput(const AbiFacts &abi, llvm::StringRef name) {
  return std::any_of(abi.IntegerOutputsInOrder.begin(),
                     abi.IntegerOutputsInOrder.end(),
                     [&](const AbiFacts::RegisterSlot &slot) {
                       return slot.UnitName == name;
                     });
}

bool isLikelyNonReturnIntegerAbiOutput(const AbiFacts &abi,
                                       llvm::StringRef name) {
  // On x86-64 SysV, RDX is listed as call-clobbered and sometimes appears in
  // ABI output metadata, but ordinary libc calls rarely return a second integer
  // value there.  Without a stronger prototype, keep it as clobber evidence.
  // AAPCS64 has the same secondary integer output register (x1).  i386 EDX is
  // intentionally excluded to leave unknown-external EDX inference unchanged.
  return isSecondaryIntegerAbiOutputUnit(abi, name) &&
         (name == "RDX" || name == "x1");
}

bool isSecondaryIntegerAbiOutputUnit(const AbiFacts &abi,
                                     llvm::StringRef name) {
  return abi.IntegerOutputsInOrder.size() > 1 &&
         abi.IntegerOutputsInOrder.front().UnitName != name &&
         std::any_of(abi.IntegerOutputsInOrder.begin(),
                     abi.IntegerOutputsInOrder.end(),
                     [&](const AbiFacts::RegisterSlot &slot) {
                       return slot.UnitName == name;
                     });
}

std::optional<NativeSignatureSlot>
integerReturnSlotForUnit(const RegisterUnit &unit, const AbiFacts &abi) {
  for (const AbiFacts::RegisterSlot &slot : abi.IntegerOutputsInOrder) {
    if (slot.UnitName == unit.Name) {
      NativeSignatureSlot result;
      result.Kind = NativeSignatureSlotKind::IntegerRegister;
      result.Unit = &unit;
      result.AbiName = slot.AbiName;
      result.MetaType = slot.MetaType;
      result.OffsetBits = slot.OffsetBits;
      result.SizeBits = slot.SizeBits;
      result.LlvmType = unit.Global->getValueType();
      return result;
    }
  }
  return integerSignatureSlot(unit);
}

std::optional<NativeSignatureSlot>
floatReturnSlotForUnit(const RegisterUnit &unit,
                       const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                       const AbiFacts &abi,
                       const llvm::APInt *observedMask) {
  // 浮点 ABI 输出（XMM0/ST0）的返回槽：按输出槽的位宽生成
  // double/x86_fp80，而不是整型 i64/i80。AArch64 的 q0/z0 是 128 位输出
  // 通道：按调用点实际观察位精确选择 float/double/i128，避免截断合法的
  // 128 位返回值。
  for (const AbiFacts::RegisterSlot &slot : abi.FloatOutputsInOrder) {
    if (slot.UnitName != unit.Name) {
      continue;
    }
    llvm::Type *type = floatTypeForSlot(unit.Global->getContext(), slot);
    if (type == nullptr) {
      if (slot.SizeBits == 128) {
        if (observedMask != nullptr && !observedMask->isZero()) {
          unsigned activeBits = observedMask->getActiveBits();
          if (activeBits <= 32) {
            type = llvm::Type::getFloatTy(unit.Global->getContext());
          } else if (activeBits <= 64) {
            type = llvm::Type::getDoubleTy(unit.Global->getContext());
          } else if (activeBits <= 128) {
            type = llvm::IntegerType::get(unit.Global->getContext(), 128);
          } else {
            return std::nullopt;
          }
        } else {
          // 兼容旧路径：没有观察掩码时保守回退到 SysV XMM0_Qa 对齐的 double。
          type = llvm::Type::getDoubleTy(unit.Global->getContext());
        }
      } else {
        return std::nullopt;
      }
    }
    return signatureSlotFromAbi(slot, units, type,
                                NativeSignatureSlotKind::FloatRegister);
  }
  return std::nullopt;
}

SignatureShape shapeForKnownExternal(
    llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes) {
  SignatureShape shape;
  const KnownExternalPrototype *known =
      knownExternalPrototype(prototypes, function.getName());
  if (known == nullptr) {
    return shape;
  }
  // 用户显式声明的非标准寄存器传参槽优先于 fixed_args / typed_params。
  auto appendExplicitParamSlots = [&]() -> bool {
    llvm::Module *module = function.getParent();
    if (module == nullptr) {
      return false;
    }
    for (const NativeRegisterSlotSpec &spec : known->ParamSlots) {
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(spec, units, *module);
      if (!slot) {
        return false;
      }
      shape.Params.push_back(*slot);
    }
    return true;
  };
  if (!known->ReturnSlots.empty()) {
    // 显式多寄存器返回：一个 callee 可以同时在 RAX/XMM0 等多个寄存器里返回，
    // 每个槽自己带宽度（i128 之类可以直接铺到 ZMM0 的 128 位子范围）。
    llvm::Module *module = function.getParent();
    if (module == nullptr) {
      return SignatureShape{};
    }
    unsigned integerIndex = 0;
    unsigned floatIndex = 0;
    unsigned stackIndex = 0;
    if (!known->ParamSlots.empty()) {
      if (!appendExplicitParamSlots()) {
        return SignatureShape{};
      }
    } else if (!known->TypedParams.empty()) {
      for (NativeExternalPrototype::ValueType type : known->TypedParams) {
        std::optional<NativeSignatureSlot> slot = typedParamSlot(
            type, integerIndex, floatIndex, stackIndex, units, abi, *module);
        if (!slot) {
          return SignatureShape{};
        }
        narrowSubWordIntegerParamSlot(*slot);
        shape.Params.push_back(*slot);
      }
    } else {
      for (unsigned index = 0; index < known->FixedArgs; ++index) {
        std::optional<NativeSignatureSlot> slot =
            untypedIntegerParamSlot(index, units, abi, *module);
        if (!slot) {
          return SignatureShape{};
        }
        shape.Params.push_back(*slot);
      }
    }
    std::vector<std::string> integerOutputRegisters;
    integerOutputRegisters.reserve(abi.IntegerOutputsInOrder.size());
    for (const AbiFacts::RegisterSlot &output : abi.IntegerOutputsInOrder) {
      integerOutputRegisters.push_back(output.UnitName);
    }
    for (const NativeRegisterSlotSpec &spec : known->ReturnSlots) {
      NativeRegisterSlotSpec resolved = spec;
      resolved.Register = mapLegacyX86ReturnRegisterForAbi(
          spec.Register, integerOutputRegisters);
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(resolved, units, *module);
      if (!slot) {
        // 寄存器名在本模块里不存在：退化成"未知外部"，不要用一个残缺的形状
        // 把调用点改坏。诊断信息见 unresolved_external_return_register。
        return SignatureShape{};
      }
      shape.Returns.push_back(*slot);
    }
    shape.VarArg = known->VarArg;
    shape.MaxArgs = known->MaxArgs;
    return shape;
  }
  if (!known->TypedParams.empty() || known->TypedReturn) {
    llvm::Module *module = function.getParent();
    if (module == nullptr) {
      return shape;
    }
    unsigned integerIndex = 0;
    unsigned floatIndex = 0;
    unsigned stackIndex = 0;
    if (!known->ParamSlots.empty()) {
      if (!appendExplicitParamSlots()) {
        return shape;
      }
    } else if (!known->TypedParams.empty()) {
      for (NativeExternalPrototype::ValueType type : known->TypedParams) {
        std::optional<NativeSignatureSlot> slot = typedParamSlot(
            type, integerIndex, floatIndex, stackIndex, units, abi, *module);
        if (!slot) {
          return shape;
        }
        narrowSubWordIntegerParamSlot(*slot);
        shape.Params.push_back(*slot);
      }
    } else {
      // 只写了类型化 return、没写 params 的原型：fixed_args 仍然是形参个数。
      // 之前这里直接跳过，导致 `{"fixed_args": 1, "return": "i64"}` 的调用点
      // 被改写成零实参（悄悄丢参数）。
      for (unsigned index = 0; index < known->FixedArgs; ++index) {
        std::optional<NativeSignatureSlot> slot =
            untypedIntegerParamSlot(index, units, abi, *module);
        if (!slot) {
          return shape;
        }
        shape.Params.push_back(*slot);
      }
    }
    if (known->TypedReturn) {
      std::optional<NativeSignatureSlot> slot =
          typedReturnSlot(*known->TypedReturn, units, abi, *module);
      if (slot) {
        shape.Returns.push_back(*slot);
      }
    }
    shape.VarArg = known->VarArg;
    shape.MaxArgs = known->MaxArgs;
    return shape;
  }
  shape.VarArg = known->VarArg;
  shape.MaxArgs = known->MaxArgs;
  if (!known->ParamSlots.empty()) {
    if (!appendExplicitParamSlots()) {
      return SignatureShape{};
    }
  } else if (llvm::Module *module = function.getParent()) {
    for (unsigned index = 0; index < known->FixedArgs; ++index) {
      std::optional<NativeSignatureSlot> slot =
          untypedIntegerParamSlot(index, units, abi, *module);
      if (!slot) {
        break;
      }
      shape.Params.push_back(*slot);
    }
  }
  return shape;
}

namespace {

bool isNativeLocalDefinitionValueImpl(llvm::Value *value,
                                      llvm::GlobalVariable *slotGlobal,
                                      std::set<llvm::Value *> &seen) {
  if (value == nullptr || !seen.insert(value).second) {
    return true;
  }
  if (llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::GlobalValue>(value)) {
    return true;
  }
  if (llvm::isa<llvm::Argument>(value)) {
    return false;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*call);
    if (!info) {
      return true;
    }
    // 跨寄存器搬运（call_out(@RAX) → call_in(@R9)，或入口值
    // entry(@R9) → call_in(@RCX)）是调用者/本函数显式写入 slotGlobal 的新
    // 值；只有同寄存器边界才是未改动的透传（同寄存器 CallOut 是 stale
    // clobber，同寄存器 Entry 是未触碰的入口寄存器），绝不能算本地定义。
    // Phase 2 的变参尾巴初始观察与 Phase 3 的尾巴过滤共用这一判据。
    return (info->Kind == NativeRegisterBoundaryKind::CallOut ||
            info->Kind == NativeRegisterBoundaryKind::Entry) &&
           slotGlobal != nullptr && info->Global != slotGlobal;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return isNativeLocalDefinitionValueImpl(cast->getOperand(0), slotGlobal,
                                            seen);
  }
  if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
    return isNativeLocalDefinitionValueImpl(freeze->getOperand(0), slotGlobal,
                                            seen);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!isNativeLocalDefinitionValueImpl(incoming, slotGlobal, seen)) {
        return false;
      }
    }
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return isNativeLocalDefinitionValueImpl(select->getTrueValue(), slotGlobal,
                                            seen) &&
           isNativeLocalDefinitionValueImpl(select->getFalseValue(), slotGlobal,
                                            seen);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    // 只有位型变换（掩码/位或/异或/移位）才保留“来自入口”这个事实：
    // `and %entry, 0xff` 仍然是入口值的位段。普通算术（add/sub/mul 等）
    // 会在本函数内产生新值，即使另一个操作数是常量，也是本地定义的实参。
    bool constantOperand = llvm::isa<llvm::Constant>(binary->getOperand(0)) ||
                           llvm::isa<llvm::Constant>(binary->getOperand(1));
    switch (binary->getOpcode()) {
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr:
      if (constantOperand) {
        llvm::Value *other = llvm::isa<llvm::Constant>(binary->getOperand(0))
                                 ? binary->getOperand(1)
                                 : binary->getOperand(0);
        return isNativeLocalDefinitionValueImpl(other, slotGlobal, seen);
      }
      return true;
    default:
      return true;
    }
  }
  // load / GEP / 其它指令：本函数内定义的实参值。
  return true;
}

} // namespace

bool isNativeLocalDefinitionValue(llvm::Value *value,
                                  llvm::GlobalVariable *slotGlobal) {
  std::set<llvm::Value *> seen;
  return isNativeLocalDefinitionValueImpl(value, slotGlobal, seen);
}

} // namespace notdec::bin2llvm
