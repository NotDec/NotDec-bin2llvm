#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"

#include <cstdlib>
#include <set>
#include <string>

namespace notdec::bin2llvm {

NativeRegisterCallInputSlot callInputSlot(const NativeSignatureSlot &slot) {
  NativeRegisterCallInputSlot input;
  if (slot.Kind == NativeSignatureSlotKind::IntegerStack ||
      slot.Kind == NativeSignatureSlotKind::FloatStack) {
    input.Kind = NativeRegisterCallInputSlotKind::Stack;
    input.StackSpace = slot.StackSpace;
    input.StackOffset = slot.StackOffset;
    input.StackSize = slot.StackSize;
    input.StackAlign = slot.StackAlign;
  } else {
    input.Kind = NativeRegisterCallInputSlotKind::Register;
    input.UnitName = slot.Unit->Name;
  }
  input.OffsetBits = slot.OffsetBits;
  input.SizeBits = slot.SizeBits;
  input.Float = slot.Kind == NativeSignatureSlotKind::FloatRegister ||
                slot.Kind == NativeSignatureSlotKind::FloatStack;
  return input;
}

NativeRegisterCallInputSlot callInputSlot(const AbiFacts::RegisterSlot &slot) {
  NativeRegisterCallInputSlot input;
  input.Kind = NativeRegisterCallInputSlotKind::Register;
  input.UnitName = slot.UnitName;
  input.OffsetBits = slot.OffsetBits;
  input.SizeBits = slot.SizeBits;
  input.Float = slot.MetaType == "float";
  return input;
}

NativeRegisterCallInputSlot callInputSlot(const AbiFacts::StackSlot &slot,
                                          unsigned stackIndex,
                                          llvm::Type *llvmType) {
  NativeRegisterCallInputSlot input;
  input.Kind = NativeRegisterCallInputSlotKind::Stack;
  input.StackSpace = slot.Space;
  uint32_t sizeBytes =
      static_cast<uint32_t>((llvmType->getScalarSizeInBits() + 7) / 8);
  uint64_t relative = stackIndex * stackSlotStep(sizeBytes, slot.Align);
  if (relative > slot.MaxSize || sizeBytes > slot.MaxSize - relative) {
    return input;
  }
  input.StackOffset = slot.Offset + relative;
  input.StackSize = sizeBytes;
  input.StackAlign = slot.Align;
  input.SizeBits = sizeBytes * 8;
  input.Float = llvmType->isFloatingPointTy();
  return input;
}

bool sameCallInputSlot(const NativeRegisterCallInputSlot &lhs,
                       const NativeRegisterCallInputSlot &rhs) {
  if (lhs.Kind != rhs.Kind || lhs.OffsetBits != rhs.OffsetBits ||
      lhs.SizeBits != rhs.SizeBits || lhs.Float != rhs.Float) {
    return false;
  }
  if (lhs.Kind == NativeRegisterCallInputSlotKind::Stack) {
    return lhs.StackSpace == rhs.StackSpace &&
           lhs.StackOffset == rhs.StackOffset &&
           lhs.StackSize == rhs.StackSize && lhs.StackAlign == rhs.StackAlign;
  }
  return lhs.UnitName == rhs.UnitName;
}

void addStackEvidenceSlots(const AbiFacts &abi, llvm::Module &module,
                           std::vector<NativeRegisterCallInputSlot> &slots,
                           unsigned startIndex, unsigned count,
                           llvm::ArrayRef<NativeRegisterCallInputSlot> fixed) {
  if (abi.StackInputsInOrder.empty() || count == 0) {
    return;
  }
  llvm::Type *slotType = llvmTypeForKnownValue(
      module, NativeExternalPrototype::ValueType::PointerSized);
  const AbiFacts::StackSlot &stack = abi.StackInputsInOrder.front();
  for (unsigned index = 0; index < count; ++index) {
    NativeRegisterCallInputSlot input =
        callInputSlot(stack, startIndex + index, slotType);
    if (input.SizeBits == 0) {
      break;
    }
    if (std::none_of(fixed.begin(), fixed.end(),
                     [&](const NativeRegisterCallInputSlot &existing) {
                       return sameCallInputSlot(existing, input);
                     })) {
      slots.push_back(std::move(input));
    }
  }
}

NativeExternalCallShapeMap buildExternalCallShapes(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes) {
  NativeExternalCallShapeMap result;
  for (llvm::Function &function : module) {
    if (function.isIntrinsic()) {
      continue;
    }
    const KnownExternalPrototype *known =
        knownExternalPrototype(prototypes, function.getName());
    if (known == nullptr) {
      continue;
    }
    // Internal definitions normally follow interprocedural register allocation,
    // not the external ABI.  A trusted vararg prototype is the exception used
    // for lifted helpers such as aprintf.
    if (!function.isDeclaration() && !known->VarArg) {
      continue;
    }
    SignatureShape signature =
        shapeForKnownExternal(function, units, abi, prototypes);
    NativeExternalCallShape callShape;
    callShape.FixedArgs = known->FixedArgs;
    callShape.VarArg = known->VarArg;
    callShape.NoReturn = known->NoReturn;
    callShape.MaxArgs = known->MaxArgs;
    callShape.FixedInputsComplete = signature.Params.size() == known->FixedArgs;
    for (const NativeSignatureSlot &slot : signature.Params) {
      callShape.Inputs.push_back(callInputSlot(slot));
    }

    // The preliminary summary reads only fixed inputs.  Keep the remaining ABI
    // slots as evidence candidates for the per-callsite inference step.
    if (callShape.VarArg) {
      auto addRemaining = [&](const AbiFacts::RegisterSlot &slot,
                              std::vector<NativeRegisterCallInputSlot> &tail) {
        NativeRegisterCallInputSlot input = callInputSlot(slot);
        if (std::none_of(callShape.Inputs.begin(), callShape.Inputs.end(),
                         [&](const NativeRegisterCallInputSlot &existing) {
                           return sameCallInputSlot(existing, input);
                         })) {
          tail.push_back(std::move(input));
        }
      };
      for (const AbiFacts::RegisterSlot &slot : abi.IntegerInputsInOrder) {
        addRemaining(slot, callShape.VarArgInputs);
      }
      for (const AbiFacts::RegisterSlot &slot : abi.FloatInputsInOrder) {
        addRemaining(slot, callShape.VarArgInputs);
      }
      unsigned fixedStack = 0;
      for (const NativeRegisterCallInputSlot &input : callShape.Inputs) {
        if (input.Kind == NativeRegisterCallInputSlotKind::Stack) {
          ++fixedStack;
        }
      }
      unsigned tailCount =
          callShape.MaxArgs == 0 ? 16 : callShape.MaxArgs - callShape.FixedArgs;
      addStackEvidenceSlots(abi, module, callShape.VarArgInputs, fixedStack,
                            tailCount, callShape.Inputs);
    }
    result.emplace(function.getName().str(), std::move(callShape));
  }
  return result;
}

std::vector<NativeRegisterCallInputSlot>
unknownExternalEvidenceSlots(const AbiFacts &abi, llvm::Module &module) {
  std::vector<NativeRegisterCallInputSlot> result;
  result.reserve(abi.IntegerInputsInOrder.size() +
                 abi.FloatInputsInOrder.size() + 16);
  for (const AbiFacts::RegisterSlot &slot : abi.IntegerInputsInOrder) {
    result.push_back(callInputSlot(slot));
  }
  // Float (SSE) arguments live in XMM registers, which lift as the low lanes
  // of the ZMM globals.  Without these slots, unknown externals that only take
  // floating-point arguments (e.g. round()) infer arity 0 and get rewritten
  // with no arguments at all.
  for (const AbiFacts::RegisterSlot &slot : abi.FloatInputsInOrder) {
    result.push_back(callInputSlot(slot));
  }
  if (!abi.StackInputsInOrder.empty()) {
    // Unknown externals need a finite evidence window.  The offsets still come
    // from cspec; this bound only stops unbounded pentry expansion.
    addStackEvidenceSlots(abi, module, result, 0, 16, {});
  }
  return result;
}

namespace {

std::string encodeExternalInputSlot(const NativeRegisterCallInputSlot &input) {
  std::string encoded = input.Kind == NativeRegisterCallInputSlotKind::Stack
                            ? "S,"
                            : "R,";
  encoded += input.UnitName;
  encoded += ',';
  encoded += input.StackSpace;
  encoded += ',';
  encoded += std::to_string(input.StackOffset);
  encoded += ',';
  encoded += std::to_string(input.StackSize);
  encoded += ',';
  encoded += std::to_string(input.StackAlign);
  encoded += ',';
  encoded += std::to_string(input.OffsetBits);
  encoded += ',';
  encoded += std::to_string(input.SizeBits);
  encoded += ',';
  encoded += input.Float ? '1' : '0';
  return encoded;
}

bool decodeExternalInputSlot(llvm::StringRef text,
                             NativeRegisterCallInputSlot &input) {
  llvm::SmallVector<llvm::StringRef, 10> fields;
  text.split(fields, ',');
  if (fields.size() != 9) {
    return false;
  }
  if (fields[0] == "S") {
    input.Kind = NativeRegisterCallInputSlotKind::Stack;
  } else if (fields[0] == "R") {
    input.Kind = NativeRegisterCallInputSlotKind::Register;
  } else {
    return false;
  }
  input.UnitName = fields[1].str();
  input.StackSpace = fields[2].str();
  if (fields[3].getAsInteger(10, input.StackOffset) ||
      fields[4].getAsInteger(10, input.StackSize) ||
      fields[5].getAsInteger(10, input.StackAlign) ||
      fields[6].getAsInteger(10, input.OffsetBits) ||
      fields[7].getAsInteger(10, input.SizeBits)) {
    return false;
  }
  if (fields[8] == "1") {
    input.Float = true;
  } else if (fields[8] == "0") {
    input.Float = false;
  } else {
    return false;
  }
  return true;
}

std::optional<std::string> externalMetadataField(const llvm::MDNode &node,
                                                  llvm::StringRef name) {
  std::string prefix = (name + "=").str();
  for (const llvm::MDOperand &operand : node.operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text == nullptr) {
      continue;
    }
    llvm::StringRef value = text->getString();
    if (value.consume_front(prefix)) {
      return value.str();
    }
  }
  return std::nullopt;
}

} // namespace

void attachNativeExternalInputMetadata(
    llvm::Module &module,
    const std::map<std::string, NativeExternalCallShape, std::less<>>
        &shapes) {
  llvm::NamedMDNode *named =
      module.getOrInsertNamedMetadata("notdec.external_inputs");
  named->clearOperands();
  llvm::LLVMContext &context = module.getContext();
  for (const auto &[callee, shape] : shapes) {
    std::string inputs;
    for (const NativeRegisterCallInputSlot &input : shape.Inputs) {
      if (!inputs.empty()) {
        inputs += ';';
      }
      inputs += encodeExternalInputSlot(input);
    }
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "callee=" + callee),
        llvm::MDString::get(context,
                            "fixed=" + std::to_string(shape.FixedArgs)),
        llvm::MDString::get(context,
                            shape.VarArg ? "vararg=1" : "vararg=0"),
        llvm::MDString::get(context,
                            "maxargs=" + std::to_string(shape.MaxArgs)),
        llvm::MDString::get(context, "inputs=" + inputs),
    };
    named->addOperand(llvm::MDNode::get(context, fields));
  }
}

std::map<std::string, NativeExternalCallShape, std::less<>>
readNativeExternalInputMetadata(llvm::Module &module) {
  std::map<std::string, NativeExternalCallShape, std::less<>> result;
  llvm::NamedMDNode *named = module.getNamedMetadata("notdec.external_inputs");
  if (named == nullptr) {
    return result;
  }
  for (llvm::MDNode *node : named->operands()) {
    if (node == nullptr) {
      continue;
    }
    std::optional<std::string> callee = externalMetadataField(*node, "callee");
    if (!callee || callee->empty()) {
      continue;
    }
    NativeExternalCallShape shape;
    if (std::optional<std::string> fixed = externalMetadataField(*node, "fixed");
        fixed && !fixed->empty()) {
      (void)llvm::StringRef(*fixed).getAsInteger(10, shape.FixedArgs);
    }
    if (std::optional<std::string> vararg = externalMetadataField(*node, "vararg")) {
      shape.VarArg = *vararg == "1";
    }
    if (std::optional<std::string> maxArgs = externalMetadataField(*node, "maxargs");
        maxArgs && !maxArgs->empty()) {
      (void)llvm::StringRef(*maxArgs).getAsInteger(10, shape.MaxArgs);
    }
    if (std::optional<std::string> inputs = externalMetadataField(*node, "inputs");
        inputs && !inputs->empty()) {
      llvm::SmallVector<llvm::StringRef, 16> entries;
      llvm::StringRef(*inputs).split(entries, ';');
      for (llvm::StringRef entry : entries) {
        NativeRegisterCallInputSlot input;
        if (!decodeExternalInputSlot(entry, input)) {
          shape.Inputs.clear();
          break;
        }
        shape.Inputs.push_back(std::move(input));
      }
    }
    result.emplace(std::move(*callee), std::move(shape));
  }
  return result;
}

void removeNativeExternalInputMetadata(llvm::Module &module) {
  if (llvm::NamedMDNode *named =
          module.getNamedMetadata("notdec.external_inputs")) {
    named->eraseFromParent();
  }
}

void attachNativeIndirectInputMetadata(
    llvm::Module &module,
    const std::map<const llvm::CallBase *,
                   std::vector<NativeRegisterCallInputSlot>> &inputs) {
  llvm::LLVMContext &context = module.getContext();
  for (const auto &[call, slots] : inputs) {
    if (call == nullptr) {
      continue;
    }
    auto *instruction =
        llvm::dyn_cast<llvm::Instruction>(const_cast<llvm::CallBase *>(call));
    if (instruction == nullptr) {
      continue;
    }
    std::string encoded;
    for (const NativeRegisterCallInputSlot &slot : slots) {
      if (!encoded.empty()) {
        encoded += ';';
      }
      encoded += encodeExternalInputSlot(slot);
    }
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "inputs=" + encoded),
    };
    instruction->setMetadata("notdec.indirect_inputs",
                             llvm::MDNode::get(context, fields));
  }
}

std::map<const llvm::CallBase *,
         std::vector<NativeRegisterCallInputSlot>>
readNativeIndirectInputMetadata(llvm::Module &module) {
  std::map<const llvm::CallBase *,
           std::vector<NativeRegisterCallInputSlot>>
      result;
  for (llvm::Function &function : module) {
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr) {
        continue;
      }
      llvm::MDNode *node = instruction.getMetadata("notdec.indirect_inputs");
      if (node == nullptr) {
        continue;
      }
      std::vector<NativeRegisterCallInputSlot> slots;
      if (std::optional<std::string> inputs =
              externalMetadataField(*node, "inputs");
          inputs && !inputs->empty()) {
        llvm::SmallVector<llvm::StringRef, 16> entries;
        llvm::StringRef(*inputs).split(entries, ';');
        for (llvm::StringRef entry : entries) {
          NativeRegisterCallInputSlot slot;
          if (!decodeExternalInputSlot(entry, slot)) {
            slots.clear();
            break;
          }
          slots.push_back(std::move(slot));
        }
      }
      result.emplace(call, std::move(slots));
    }
  }
  return result;
}

void removeNativeIndirectInputMetadata(llvm::Module &module) {
  for (llvm::Function &function : module) {
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (instruction.getMetadata("notdec.indirect_inputs") != nullptr) {
        instruction.setMetadata("notdec.indirect_inputs", nullptr);
      }
    }
  }
}

bool isLikelyX86_64SysVAbi(const AbiFacts &abi) {
  static constexpr const char *expected[] = {"RDI", "RSI", "RDX",
                                             "RCX", "R8",  "R9"};
  constexpr unsigned expectedCount = sizeof(expected) / sizeof(expected[0]);
  if (abi.IntegerInputsInOrder.size() < expectedCount) {
    return false;
  }
  for (unsigned index = 0; index < expectedCount; ++index) {
    if (abi.IntegerInputsInOrder[index].UnitName != expected[index]) {
      return false;
    }
  }
  return true;
}

unsigned localDefinitionPrefix(
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots) {
  // 参数证据由两类槽组成：
  //   - 透传槽（ForwardedEntryLike）：未触碰的入口值，或整寄存器入口值拷贝
  //     （`mov rdi, rsi`；这类写的 Origin 已经按 LocalDefinition 记——目标
  //     寄存器被显式写过——但值仍然是透传值）；
  //   - 本地定义槽（LocalDefinition）：调用点前显式写出的计算值。
  //
  // 计数规则（2026-11-30 修订）：
  //   1. 前导透传段：从 0 开始连续的 ForwardedEntryLike 槽。wrapper 把入口
  //      参数原位传下去时这些寄存器不会留下 Local 标记。段内显式拷贝过的
  //      位置给出实参个数的下界 copiesPrefix：`mov rdi, rsi; call f` 里 RDI
  //      是实参，后面未触碰的 RSI..R9 不是。
  //   2. 连续本地段：透传段之后连续的 LocalDefinition 槽（包含拷贝写）。
  //      尾部已被本函数读过的 local 只是给别的用途准备的临时值，不计。
  //   3. 栈槽：寄存器参数区没被占满时，第一个 Local 栈槽说明 [rsp+0..] 是
  //      本地栈对象初始化（FUN_fb2e0 的 `mov QWORD PTR [rsp], 0`），不能借
  //      它把前面几个未写的寄存器槽反向点亮成实参；此时只保留 copiesPrefix。
  //      i386 cdecl 没有寄存器输入槽，整段按栈槽数。
  unsigned leadingEntry = 0;
  for (const NativeRegisterCallsiteSlotEvidence &slot : slots) {
    if (slot.Index != leadingEntry) {
      break;
    }
    if (!slot.ForwardedEntryLike) {
      break;
    }
    ++leadingEntry;
  }
  unsigned copiesPrefix = 0;
  unsigned inputPrefix = 0;
  for (unsigned index = 0; index < leadingEntry; ++index) {
    const NativeRegisterCallsiteSlotEvidence &slot = slots[index];
    if (slot.ExplicitCopy) {
      copiesPrefix = index + 1;
    }
    // 只有"函数自己的输入"或显式拷贝过的寄存器才值得转发：转发一个函数
    // 从未当输入用过的寄存器只会在调用点凭空造一条入口读。
    if (slot.ExplicitCopy ||
        (slot.Origin == NativeRegisterCallsiteValueOrigin::ForwardedEntry &&
         slot.CallerInput)) {
      inputPrefix = index + 1;
    }
  }
  if (leadingEntry > 0 && leadingEntry < slots.size() &&
      slots[leadingEntry].Kind == NativeRegisterCallInputSlotKind::Stack) {
    return copiesPrefix;
  }
  unsigned localCount = 0;
  unsigned trailingConsumed = 0;
  for (const NativeRegisterCallsiteSlotEvidence &slot : slots.drop_front(
           std::min<size_t>(leadingEntry, slots.size()))) {
    if (slot.Origin != NativeRegisterCallsiteValueOrigin::LocalDefinition) {
      break;
    }
    ++localCount;
    // 已被读过的 local 只在连续证据的尾部排除：尾部之外（后面还有别的局部
    // 实参）说明这个寄存器仍然要给调用留值，例如 suffix 先放进 R8、再
    // `mov %r8,%rdx` 填 prefix，此时 R8 和 RDX 都是实参。
    trailingConsumed = slot.ConsumedLocal ? trailingConsumed + 1 : 0;
  }
  // 纯透传（没有任何本地写）时，只有显式拷贝过的寄存器才是实参证据。
  if (localCount == 0) {
    return copiesPrefix;
  }
  // 连续本地段全部已被本函数读过：这些写只是给别的用途准备的临时值，
  // 不能凭它们保留整个前导透传段；但前导段里"函数自己的输入 / 显式拷贝"
  // 的寄存器仍然是能免费转发下去的实参（hexx64 FUN_4b090 的 devirt 调用：
  // RDX 被 cmp 消费、RSI 不是函数输入 → 只剩 RDI）。
  if (localCount == trailingConsumed) {
    return copiesPrefix > inputPrefix ? copiesPrefix : inputPrefix;
  }
  return leadingEntry + localCount - trailingConsumed;
}

std::vector<NativeRegisterCallsiteSlotEvidence>
renumberedSlotsByKind(const NativeRegisterExternalCallsite &callsite,
                      bool wantFloat) {
  std::vector<NativeRegisterCallsiteSlotEvidence> result;
  for (NativeRegisterCallsiteSlotEvidence slot : callsite.Slots) {
    if (slot.Float != wantFloat) {
      continue;
    }
    slot.Index = result.size();
    result.push_back(std::move(slot));
  }
  return result;
}

bool hasLocalDefinitionAfter(
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots, unsigned prefix) {
  // Stack evidence slots extend past the outgoing argument area into the
  // local frame, where local-variable stores are also LocalDefinition.  A
  // "hole" in stack origins is therefore normally a frame overlap, not a real
  // argument discontinuity, so only register slots keep this signal.
  return llvm::any_of(
      slots.drop_front(std::min<size_t>(prefix, slots.size())),
      [](const NativeRegisterCallsiteSlotEvidence &slot) {
        return slot.Origin ==
                   NativeRegisterCallsiteValueOrigin::LocalDefinition &&
               slot.Kind != NativeRegisterCallInputSlotKind::Stack;
      });
}

NativeRegisterCallInputSlot
callInputSlot(const NativeRegisterCallsiteSlotEvidence &slot) {
  NativeRegisterCallInputSlot input;
  input.Kind = slot.Kind;
  input.UnitName = slot.UnitName;
  input.StackSpace = slot.StackSpace;
  input.StackOffset = slot.StackOffset;
  input.StackSize = slot.StackSize;
  input.StackAlign = slot.StackAlign;
  input.OffsetBits = slot.OffsetBits;
  input.SizeBits = slot.SizeBits;
  input.Float = slot.Float;
  return input;
}

std::optional<NativeSignatureSlot>
makeSignatureSlotForCallInput(
    const NativeRegisterCallInputSlot &input,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::LLVMContext &context) {
  if (input.Kind == NativeRegisterCallInputSlotKind::Stack) {
    if (input.Float) {
      llvm::Type *type = floatTypeForSizeBits(context, input.SizeBits);
      if (type == nullptr) {
        return std::nullopt;
      }
      NativeSignatureSlot slot;
      slot.Kind = NativeSignatureSlotKind::FloatStack;
      slot.AbiName =
          input.StackSpace + "+" + std::to_string(input.StackOffset);
      slot.StackSpace = input.StackSpace;
      slot.StackOffset = input.StackOffset;
      slot.StackSize = input.StackSize;
      slot.StackAlign = input.StackAlign;
      slot.OffsetBits = 0;
      slot.SizeBits = input.SizeBits;
      slot.LlvmType = type;
      return slot;
    }
    llvm::Type *type = llvm::IntegerType::get(context, input.SizeBits);
    NativeSignatureSlot slot;
    slot.Kind = NativeSignatureSlotKind::IntegerStack;
    slot.AbiName = input.StackSpace + "+" + std::to_string(input.StackOffset);
    slot.StackSpace = input.StackSpace;
    slot.StackOffset = input.StackOffset;
    slot.StackSize = input.StackSize;
    slot.StackAlign = input.StackAlign;
    slot.OffsetBits = 0;
    slot.SizeBits = input.SizeBits;
    slot.LlvmType = type;
    return slot;
  }

  const RegisterUnit *unit = unitByName(units, input.UnitName);
  if (unit == nullptr) {
    return std::nullopt;
  }
  if (!input.Float) {
    return integerSignatureSlot(*unit);
  }
  llvm::Type *type = floatTypeForSizeBits(context, input.SizeBits);
  if (type == nullptr) {
    return std::nullopt;
  }
  NativeSignatureSlot slot;
  slot.Kind = NativeSignatureSlotKind::FloatRegister;
  slot.Unit = unit;
  slot.AbiName = input.UnitName;
  slot.MetaType = "float";
  slot.OffsetBits = input.OffsetBits;
  slot.SizeBits = input.SizeBits;
  slot.LlvmType = type;
  return slot;
}

std::optional<unsigned> constantLowByteBeforeCall(
    const NativeRegisterExternalCallsite &callsite,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::StringRef registerName) {
  auto unitIt =
      std::find_if(units.begin(), units.end(), [&](const auto &entry) {
        return entry.second.Name == registerName;
      });
  if (unitIt == units.end() || callsite.Call == nullptr ||
      callsite.Call->getParent() == nullptr) {
    return std::nullopt;
  }
  llvm::GlobalVariable *global = unitIt->first;
  for (auto it = callsite.Call->getIterator();
       it != callsite.Call->getParent()->begin();) {
    --it;
    llvm::Instruction &inst = const_cast<llvm::Instruction &>(*it);
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      RegisterAccess access = registerStore(*store, units);
      if (access.Unit == nullptr || access.Unit->Global != global) {
        continue;
      }
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
      if (constant == nullptr) {
        return std::nullopt;
      }
      return static_cast<unsigned>(constant->getZExtValue() & 0xffu);
    }
    if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*otherCall)) {
        if (partial->Global != global) {
          continue;
        }
        if (partial->BitOffset != 0 || partial->WriteWidth < 8) {
          return std::nullopt;
        }
        auto *constant = llvm::dyn_cast<llvm::ConstantInt>(partial->Value);
        if (constant == nullptr) {
          return std::nullopt;
        }
        return static_cast<unsigned>(constant->getZExtValue() & 0xffu);
      }
      if (isAnalyzableCall(*otherCall)) {
        return std::nullopt;
      }
    }
  }
  return std::nullopt;
}

NativeRegisterEliminationWarning externalInferenceWarning(llvm::StringRef callee,
                                                         llvm::StringRef detail,
                                                         llvm::StringRef reason,
                                                         unsigned uses) {
  NativeRegisterEliminationWarning warning;
  warning.FunctionName = "<external-signature>";
  warning.CalleeName = callee.str();
  warning.RegisterName = detail.str();
  warning.Kind = "signature";
  warning.Reason = reason.str();
  warning.Uses = uses;
  return warning;
}

NativeRegisterEliminationWarning
varArgInferenceWarning(const NativeRegisterExternalCallsite &callsite,
                       llvm::StringRef detail, llvm::StringRef reason) {
  NativeRegisterEliminationWarning warning;
  warning.FunctionName = callsite.CallerName;
  warning.CalleeName = callsite.CalleeName;
  warning.RegisterName = detail.str();
  warning.Kind = "signature";
  warning.Reason = reason.str();
  warning.Uses = 1;
  return warning;
}

llvm::StringRef originName(NativeRegisterCallsiteValueOrigin origin) {
  switch (origin) {
  case NativeRegisterCallsiteValueOrigin::LocalDefinition:
    return "local";
  case NativeRegisterCallsiteValueOrigin::ForwardedEntry:
    return "entry";
  case NativeRegisterCallsiteValueOrigin::CallClobber:
    return "call_clobber";
  case NativeRegisterCallsiteValueOrigin::Mixed:
    return "mixed";
  case NativeRegisterCallsiteValueOrigin::Unknown:
    return "unknown";
  }
  return "unknown";
}

const NativeRegisterCallsiteSlotEvidence *
slotAtPrefix(llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots,
             unsigned prefix) {
  if (prefix >= slots.size()) {
    return nullptr;
  }
  return &slots[prefix];
}

std::string slotDetail(const NativeRegisterCallsiteSlotEvidence &slot) {
  if (slot.Kind == NativeRegisterCallInputSlotKind::Stack) {
    return slot.StackSpace + "+" + std::to_string(slot.StackOffset) + "[" +
           std::to_string(slot.SizeBits) + "]=" + originName(slot.Origin).str();
  }
  return slot.UnitName + "[" + std::to_string(slot.OffsetBits) + ":" +
         std::to_string(slot.SizeBits) + "]=" + originName(slot.Origin).str();
}

void warnIfStoppedAtCallClobber(
    std::vector<NativeRegisterEliminationWarning> &warnings,
    const NativeRegisterExternalCallsite &callsite,
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots, unsigned prefix,
    llvm::StringRef reason) {
  const NativeRegisterCallsiteSlotEvidence *slot = slotAtPrefix(slots, prefix);
  if (slot == nullptr ||
      slot->Origin != NativeRegisterCallsiteValueOrigin::CallClobber) {
    return;
  }
  warnings.push_back(
      varArgInferenceWarning(callsite, slotDetail(*slot), reason));
}

std::string calleeNameForWarning(const llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  return callee == nullptr ? std::string("<indirect>")
                           : callee->getName().str();
}

std::string slotRegisterName(const NativeSignatureSlot &slot) {
  if (slot.Kind == NativeSignatureSlotKind::IntegerStack ||
      slot.Kind == NativeSignatureSlotKind::FloatStack) {
    return slot.StackSpace + "+" + std::to_string(slot.StackOffset);
  }
  if (slot.Unit != nullptr) {
    return slot.Unit->Name;
  }
  return slot.AbiName;
}

NativeRegisterEliminationWarning callSlotWarning(const llvm::CallBase &call,
                                                const NativeSignatureSlot &slot,
                                                llvm::StringRef kind,
                                                llvm::StringRef reason) {
  NativeRegisterEliminationWarning warning;
  const llvm::Function *function = call.getFunction();
  warning.FunctionName =
      function == nullptr ? std::string("") : function->getName().str();
  warning.CalleeName = calleeNameForWarning(call);
  warning.RegisterName = slotRegisterName(slot);
  warning.Kind = kind.str();
  warning.Reason = reason.str();
  warning.Uses = 1;
  return warning;
}

NativeRegisterEliminationWarning
callRegisterWarning(const llvm::CallBase &call, llvm::StringRef registerName,
                    llvm::StringRef kind, llvm::StringRef reason) {
  NativeRegisterEliminationWarning warning;
  const llvm::Function *function = call.getFunction();
  warning.FunctionName =
      function == nullptr ? std::string("") : function->getName().str();
  warning.CalleeName = calleeNameForWarning(call);
  warning.RegisterName = registerName.str();
  warning.Kind = kind.str();
  warning.Reason = reason.str();
  warning.Uses = 1;
  return warning;
}

std::string registerNameForRange(const RegisterRangeKey &range) {
  return range.Global == nullptr ? std::string("")
                                 : range.Global->getName().str();
}

NativeRegisterEliminationWarning callRangeWarning(const llvm::CallBase &call,
                                                 const RegisterRangeKey &range,
                                                 llvm::StringRef kind,
                                                 llvm::StringRef reason) {
  NativeRegisterEliminationWarning warning =
      callRegisterWarning(call, registerNameForRange(range), kind, reason);
  warning.RangeBitOffset = range.BitOffset;
  warning.RangeBitWidth = range.BitWidth;
  return warning;
}

NativeRegisterEliminationWarning
returnSlotWarning(const llvm::Function &function,
                  const NativeSignatureSlot &slot, llvm::StringRef reason) {
  NativeRegisterEliminationWarning warning;
  warning.FunctionName = function.getName().str();
  warning.CalleeName = "<return>";
  warning.RegisterName = slotRegisterName(slot);
  warning.Kind = "return_binding";
  warning.Reason = reason.str();
  warning.Uses = 1;
  return warning;
}

NativeExternalCallsiteShapeMap inferExternalCallShapes(
    NativeExternalPrototypeMap &prototypes,
    const NativeRegisterSummary &baseSummary,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    std::vector<NativeRegisterEliminationWarning> &warnings,
    bool annotateVarArgTailInputs) {
  NativeExternalCallsiteShapeMap callsiteShapes;
  // Phase 1 已按逐调用点证据接受为 vararg 尾巴的槽位。FunctionBuilder 只对
  // 这些槽发出的 call_in 挂 !notdec.vararg_forwarded_entry，供 Phase 2/3
  // 放行（它们的 SSA 值可能是同寄存器入口或已替换后的 Argument，不能再被
  // isNativeLocalDefinitionValue 二次过滤）。未触碰的入口寄存器从未进入
  // acceptsVarArgTail/tailInputs，因此绝不会带该标记。
  std::map<const llvm::CallBase *,
           std::vector<NativeRegisterCallInputSlot>>
      varArgTailInputs;
  std::set<std::string> zeroOperandWarned;
  std::map<std::string, std::vector<unsigned>> aritiesByCallee;
  std::map<std::string, std::vector<std::pair<unsigned, unsigned>>>
      intFloatAritiesByCallee;
  // 未知外部（没有原型）各调用点的证据槽位。元数不一致时要按"固定 min + 每点
  // 自己的尾巴"建模，必须保留每个点自己的前缀。
  struct UnknownExternalSite {
    const llvm::CallBase *Call = nullptr;
    unsigned IntegerCount = 0;
    unsigned FloatCount = 0;
    std::vector<NativeRegisterCallsiteSlotEvidence> IntegerSlots;
    std::vector<NativeRegisterCallsiteSlotEvidence> FloatSlots;
  };
  std::map<std::string, std::vector<UnknownExternalSite>> unknownSitesByCallee;
  // SysV x86-64 passes the SSE register count for varargs in AL.  AAPCS64 has
  // no such convention, so only consult @RAX when the module uses the SysV ABI.
  std::optional<AbiFacts> abiFacts;
  for (const NativeRegisterExternalCallsite &callsite :
       baseSummary.ExternalCallsites) {
    if (callsite.Call != nullptr &&
        callsite.Call->getModule() != nullptr) {
      abiFacts = collectAbiFacts(*callsite.Call->getModule(), units);
      break;
    }
  }
  for (const NativeRegisterExternalCallsite &callsite :
       baseSummary.ExternalCallsites) {
    if (callsite.Kind == NativeRegisterExternalCallsiteKind::InternalVarArg) {
      continue;
    }
    if (callsite.Kind == NativeRegisterExternalCallsiteKind::UnknownExternal) {
      if (!callsite.Indirect) {
        // Integer and float (SSE) arguments occupy independent register
        // sequences in the SysV ABI, so count each sequence separately.  A
        // plain serialized prefix would stop at the first argument of the
        // other class (e.g. f(int, double) would stop at RSI) and undercount.
        std::vector<NativeRegisterCallsiteSlotEvidence> integerSlots =
            renumberedSlotsByKind(callsite, false);
        std::vector<NativeRegisterCallsiteSlotEvidence> floatSlots =
            renumberedSlotsByKind(callsite, true);
        unsigned integerCount = localDefinitionPrefix(integerSlots);
        unsigned floatCount = localDefinitionPrefix(floatSlots);
        aritiesByCallee[callsite.CalleeName].push_back(integerCount +
                                                       floatCount);
        intFloatAritiesByCallee[callsite.CalleeName].push_back(
            {integerCount, floatCount});
        warnIfStoppedAtCallClobber(
            warnings, callsite, integerSlots, integerCount,
            "unknown_external_arity_stopped_at_call_clobber");
        if (callsite.Call != nullptr && callsite.Call->arg_size() == 0 &&
            integerCount + floatCount > 0 &&
            zeroOperandWarned.insert(callsite.CalleeName).second) {
          warnings.push_back(varArgInferenceWarning(
              callsite,
              "operands=0 inferred=" +
                  std::to_string(integerCount + floatCount),
              "zero_operand_callsite_inferred_args"));
        }

        // 浮点侧的 ZMM 寄存器在函数入口就是 ABI call-clobber，绝大多数调用点
        // 根本没有浮点参数证据（floatCount==0），第一个槽就是 clobber 不算
        // "证据被打断"，只在已有浮点参数证据后才报告。
        if (floatCount > 0) {
          warnIfStoppedAtCallClobber(
              warnings, callsite, floatSlots, floatCount,
              "float_unknown_external_arity_stopped_at_call_clobber");
        }
        if (callsite.Call != nullptr) {
          UnknownExternalSite site;
          site.Call = callsite.Call;
          site.IntegerCount = integerCount;
          site.FloatCount = floatCount;
          site.IntegerSlots = std::move(integerSlots);
          site.FloatSlots = std::move(floatSlots);
          unknownSitesByCallee[callsite.CalleeName].push_back(std::move(site));
        }
      }
      continue;
    }

    if (callsite.Call == nullptr) {
      continue;
    }
    NativeExternalCallShape shape;
    shape.Inputs = callsite.FixedInputs;
    shape.FixedArgs = callsite.FixedArgs;
    shape.VarArg = true;
    shape.MaxArgs = callsite.MaxArgs;
    shape.FixedInputsComplete = callsite.FixedInputsComplete;
    std::vector<NativeRegisterCallInputSlot> acceptedTailInputs;

    if (!callsite.FixedInputsComplete) {
      warnings.push_back(varArgInferenceWarning(
          callsite, "fixed=" + std::to_string(callsite.FixedArgs),
          "incomplete_fixed_vararg_mapping"));
      callsiteShapes.emplace(callsite.Call, std::move(shape));
      continue;
    }
    std::vector<NativeRegisterCallsiteSlotEvidence> integerSlots =
        renumberedSlotsByKind(callsite, false);
    std::vector<NativeRegisterCallsiteSlotEvidence> floatSlots =
        renumberedSlotsByKind(callsite, true);
    std::optional<unsigned> sseVarArgs =
        abiFacts && isLikelyX86_64SysVAbi(*abiFacts)
            ? constantLowByteBeforeCall(callsite, units, "RAX")
            : std::nullopt;
    // 已知变参尾参的接受规则与 localDefinitionPrefix 的 inputPrefix 一致：
    // 本地显式写（LocalDefinition）、显式寄存器拷贝（ExplicitCopy，
    // 如 mov %rdi,%rcx）、或"函数自己读过的入口值原位透传"
    // （ForwardedEntry + CallerInput）都说明该槽是为本次调用准备的。
    // 未触碰且非 CallerInput 的寄存器不能凭 ForwardedEntry 混进尾巴，
    // 否则会凭空造入口读、放大成 gap_read。
    auto acceptsVarArgTail =
        [](const NativeRegisterCallsiteSlotEvidence &slot) {
          if (slot.Origin ==
              NativeRegisterCallsiteValueOrigin::LocalDefinition) {
            return true;
          }
          if (slot.Kind == NativeRegisterCallInputSlotKind::Stack ||
              slot.Origin == NativeRegisterCallsiteValueOrigin::CallClobber ||
              slot.Origin == NativeRegisterCallsiteValueOrigin::Unknown) {
            return false;
          }
          if (slot.ExplicitCopy) {
            return true;
          }
          return slot.Origin ==
                     NativeRegisterCallsiteValueOrigin::ForwardedEntry &&
                 slot.CallerInput;
        };
    if (sseVarArgs && *sseVarArgs != 0) {
      unsigned wanted = std::min<unsigned>(*sseVarArgs, floatSlots.size());
      unsigned added = 0;
      for (const NativeRegisterCallsiteSlotEvidence &slot : floatSlots) {
        if (added >= wanted || !acceptsVarArgTail(slot)) {
          break;
        }
        NativeRegisterCallInputSlot input = callInputSlot(slot);
        shape.Inputs.push_back(input);
        acceptedTailInputs.push_back(std::move(input));
        ++added;
      }
      if (added < *sseVarArgs) {
        warnings.push_back(
            varArgInferenceWarning(callsite,
                                   "float_tail=" + std::to_string(added) + "/" +
                                       std::to_string(*sseVarArgs),
                                   "incomplete_float_vararg_mapping"));
        warnIfStoppedAtCallClobber(
            warnings, callsite, floatSlots, added,
            "float_vararg_evidence_stopped_at_call_clobber");
      }
      // 同一调用点可以同时带浮点与整型变参（%al 只数向量寄存器个数）：
      // 收完浮点尾巴后不要 continue，继续往下收集整型尾参。
    }

    // Walk the evidence in source order.  A store wider than the evidence
    // grid (e.g. an i386 8-byte fstpl double inside a 4-byte grid) widens the
    // vararg slot and covers the following grid slots; without this, binding
    // would mismatch on the store type and the covered upper half would look
    // like a hole that truncates the tail.
    std::vector<NativeRegisterCallInputSlot> tailInputs;
    std::vector<bool> tailConsumed;
    unsigned consumedSlots = 0;
    for (unsigned cursor = 0; cursor < integerSlots.size();) {
      const NativeRegisterCallsiteSlotEvidence &evidence = integerSlots[cursor];
      if (!acceptsVarArgTail(evidence)) {
        break;
      }
      NativeRegisterCallInputSlot input = callInputSlot(evidence);
      unsigned covered = 1;
      if (evidence.StoreSizeBytes != 0 && evidence.StackSize != 0 &&
          evidence.StoreSizeBytes % evidence.StackSize == 0) {
        unsigned wideSlots = evidence.StoreSizeBytes / evidence.StackSize;
        if (wideSlots >= 1) {
          input.StackSize = evidence.StoreSizeBytes;
          input.SizeBits = evidence.StoreSizeBytes * 8;
          input.Float = evidence.StoreIsFloat;
          covered = std::min<unsigned>(
              wideSlots, static_cast<unsigned>(integerSlots.size() - cursor));
        }
      }
      tailInputs.push_back(std::move(input));
      tailConsumed.push_back(evidence.ConsumedLocal);
      consumedSlots += covered;
      cursor += covered;
    }
    // 与 localDefinitionPrefix 的尾部裁剪保持一致：`or $0x90900, %edx;
    // mov %edx, %esi; jmp open_safer` 里 RDX 的本地写只是把算好的 flags
    // 转交给固定参 RSI 后留在原寄存器的临时值（ConsumedLocal），不是
    // 第 3 个变参。只裁掉尾部连续的已消费槽；中间/尾部还有未消费的真实
    // 变参槽时保持原样（那个槽仍然要给调用留值）。
    while (!tailInputs.empty() && tailConsumed.back()) {
      tailInputs.pop_back();
      tailConsumed.pop_back();
    }
    unsigned rawPrefix = tailInputs.size();
    unsigned allowed = integerSlots.size();
    if (callsite.MaxArgs != 0) {
      unsigned maxTail = callsite.MaxArgs > callsite.FixedArgs
                             ? callsite.MaxArgs - callsite.FixedArgs
                             : 0;
      allowed = std::min(allowed, maxTail);
    }
    unsigned inferredTail = std::min(rawPrefix, allowed);
    for (unsigned index = 0; index < inferredTail; ++index) {
      shape.Inputs.push_back(tailInputs[index]);
      acceptedTailInputs.push_back(tailInputs[index]);
    }
    if (callsite.Call != nullptr && !acceptedTailInputs.empty()) {
      varArgTailInputs[callsite.Call] = std::move(acceptedTailInputs);
    }
    if (rawPrefix > allowed) {
      warnings.push_back(
          varArgInferenceWarning(callsite,
                                 "tail=" + std::to_string(rawPrefix) +
                                     "/max=" + std::to_string(allowed),
                                 "vararg_evidence_truncated_by_max_args"));
    }
    if (hasLocalDefinitionAfter(integerSlots, consumedSlots + 1)) {
      warnings.push_back(varArgInferenceWarning(
          callsite, "tail=" + std::to_string(inferredTail),
          "non_contiguous_vararg_evidence"));
    }
    warnIfStoppedAtCallClobber(warnings, callsite, integerSlots, consumedSlots,
                               "vararg_evidence_stopped_at_call_clobber");
    callsiteShapes.emplace(callsite.Call, std::move(shape));
  }

  for (const auto &[callee, arities] : aritiesByCallee) {
    unsigned minArity = *std::min_element(arities.begin(), arities.end());
    unsigned maxArity = *std::max_element(arities.begin(), arities.end());
    std::string detail = "arity=" + std::to_string(minArity) + ".." +
                         std::to_string(maxArity) +
                         (minArity != maxArity
                              ? "/final=(fixed=" + std::to_string(minArity) +
                                    ",...)"
                              : "/final=" + std::to_string(maxArity));
    if (minArity != maxArity) {
      warnings.push_back(externalInferenceWarning(
          callee, detail, "inconsistent_unknown_external_arity",
          arities.size()));
    }
    if (maxArity == 0) {
      warnings.push_back(externalInferenceWarning(
          callee, detail, "unresolved_unknown_external_signature",
          arities.size()));
      continue;
    }
    // 各调用点证据推出来的元数不一致时，真实函数几乎只能是变参：非变参函数在
    // 所有调用点元数相同。按"固定 min + 每点自己的尾巴"建模（声明成
    // (fixed, ...)），避免把 max 强加给所有调用点 —— 那会让只传 3 个参数的
    // av_log(NULL, level, "msg") 也去凑 11 个没人传的实参，每个都变成 unknown。
    // 单点元数可以小于 min 的只有推理噪声；min 作为固定前缀是这里最保守的
    // 公共部分，剩下的按点传。
    bool inferredVarArg = minArity != maxArity;
    NativeExternalPrototype prototype;
    prototype.FixedArgs = inferredVarArg ? minArity : maxArity;
    prototype.VarArg = inferredVarArg;
    prototype.MaxArgs = inferredVarArg ? maxArity : 0;
    // The first pass only infers input arity.  Do not cap unknown external
    // returns to the built-in one-register default; later liveness decides them.
    prototype.MaxReturnRegisters = std::numeric_limits<unsigned>::max();
    // Prefer the callsite that reaches maxArity with the most float
    // arguments: typed params let the rewrite bind them to XMM slots instead
    // of overflowing into integer/stack slots.  Integer arguments are assumed
    // to come first (the common C shape is a handle/pointer followed by
    // floating data); interleaved float-in-the-middle shapes stay untyped.
    // 变参原型只给固定前缀定型，尾巴由每个调用点自己的证据决定。
    unsigned bestIntegerCount = 0;
    unsigned bestFloatCount = 0;
    for (const auto &[integerCount, floatCount] :
         intFloatAritiesByCallee[callee]) {
      if (integerCount + floatCount == maxArity &&
          floatCount > bestFloatCount) {
        bestIntegerCount = integerCount;
        bestFloatCount = floatCount;
      }
    }
    if (!inferredVarArg && bestFloatCount > 0) {
      prototype.TypedParams.reserve(maxArity);
      for (unsigned index = 0; index < bestIntegerCount; ++index) {
        prototype.TypedParams.push_back(
            NativeExternalPrototype::ValueType::PointerSized);
      }
      for (unsigned index = 0; index < bestFloatCount; ++index) {
        prototype.TypedParams.push_back(
            NativeExternalPrototype::ValueType::Double);
      }
    }
    prototypes[callee] = std::move(prototype);
    if (inferredVarArg) {
      auto sitesIt = unknownSitesByCallee.find(callee);
      if (sitesIt != unknownSitesByCallee.end()) {
        for (const UnknownExternalSite &site : sitesIt->second) {
          if (site.Call == nullptr) {
            continue;
          }
          // Inputs 的前 shape.Params.size() 项对应固定前缀（callParamSlots
          // 只取后面的尾巴），所以顺序按证据的整数序列在前、浮点序列在后，
          // 与上面 TypedParams 的"整数参数在前"约定一致。
          NativeExternalCallShape shape;
          shape.VarArg = true;
          shape.FixedArgs = minArity;
          shape.MaxArgs = maxArity;
          shape.FixedInputsComplete = true;
          std::vector<NativeRegisterCallInputSlot> siteTailInputs;
          for (unsigned index = 0; index < site.IntegerCount; ++index) {
            NativeRegisterCallInputSlot input =
                callInputSlot(site.IntegerSlots[index]);
            shape.Inputs.push_back(input);
            // 未定型变参原型的固定前缀只占整数输入序列：超出 minArity
            // 的整数槽与全部浮点槽都可能按调用点尾巴下沉。
            if (index >= minArity) {
              siteTailInputs.push_back(std::move(input));
            }
          }
          for (unsigned index = 0; index < site.FloatCount; ++index) {
            NativeRegisterCallInputSlot input =
                callInputSlot(site.FloatSlots[index]);
            shape.Inputs.push_back(input);
            siteTailInputs.push_back(std::move(input));
          }
          if (!siteTailInputs.empty()) {
            varArgTailInputs[site.Call] = std::move(siteTailInputs);
          }
          callsiteShapes.emplace(site.Call, std::move(shape));
        }
      }
    }
    warnings.push_back(externalInferenceWarning(
        callee, detail,
        inferredVarArg ? "inferred_unknown_external_vararg"
                       : "inferred_unknown_external_arity",
        arities.size()));
  }
  // 把调用点接受的 vararg 尾巴槽交给 FunctionBuilder（只在 Phase 1 内部
  // 使用，最终由 FunctionBuilder / Phase 3 清理，不进入最终 IR）。legacy
  // 单体路径不消费这份 metadata，默认不挂，避免残留到最终 IR。
  if (annotateVarArgTailInputs) {
    for (const auto &[call, slots] : varArgTailInputs) {
      if (call == nullptr || slots.empty()) {
        continue;
      }
      auto *instruction = llvm::dyn_cast<llvm::Instruction>(
          const_cast<llvm::CallBase *>(call));
      if (instruction == nullptr || instruction->getParent() == nullptr) {
        continue;
      }
      llvm::LLVMContext &context = instruction->getContext();
      llvm::SmallVector<llvm::Metadata *, 8> operands;
      operands.reserve(slots.size());
      for (const NativeRegisterCallInputSlot &slot : slots) {
        operands.push_back(llvm::MDString::get(
            context, slot.UnitName + "," + std::to_string(slot.OffsetBits) +
                         "," + std::to_string(slot.SizeBits) + "," +
                         (slot.Float ? "1" : "0")));
      }
      instruction->setMetadata("notdec.vararg_tail_inputs",
                               llvm::MDNode::get(context, operands));
    }
  }
  return callsiteShapes;
}

namespace {

// Strip the pointer/integer casts that appear between a value and its defining
// memory access in lifted IR.  Both instructions and constant expressions are
// handled: LLVM folds cast chains on globals into ConstantExpr operators.
const llvm::Value *stripPointerAndIntCasts(const llvm::Value *value) {
  for (unsigned depth = 0; depth < 4; ++depth) {
    const auto *op = llvm::dyn_cast_or_null<llvm::Operator>(value);
    if (op == nullptr) {
      break;
    }
    switch (op->getOpcode()) {
    case llvm::Instruction::IntToPtr:
    case llvm::Instruction::PtrToInt:
    case llvm::Instruction::BitCast:
    case llvm::Instruction::AddrSpaceCast:
      if (op->getNumOperands() == 0) {
        return value;
      }
      value = op->getOperand(0);
      continue;
    default:
      return value;
    }
  }
  return value;
}

// Forward a scratch-register store-to-load pair inside one basic block.  The
// lifter sometimes leaves `mov %vptr, @RAX; %rax = load @RAX` in the IR even
// though no forwarding happened, so a value consumed through @RAX looks like an
// entry register read.  Walking backward to the nearest write to the same
// register global recovers the real producer; calls that may clobber the
// register stop the walk, as does a partial write that does not cover it.
const llvm::Value *peelSameBlockRegisterStoreLoad(const llvm::Value *value) {
  const llvm::Value *v = stripPointerAndIntCasts(value);
  const auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(v);
  if (load == nullptr || load->getParent() == nullptr) {
    return v;
  }
  const auto *regGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
      load->getPointerOperand()->stripPointerCasts());
  if (regGlobal == nullptr) {
    return v;
  }
  for (const llvm::Instruction *inst = load->getPrevNode(); inst != nullptr;
       inst = inst->getPrevNode()) {
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
      if (store->getPointerOperand()->stripPointerCasts() != regGlobal) {
        continue;
      }
      const llvm::Value *stored = store->getValueOperand();
      if (stored->getType() == load->getType() ||
          stored->getType()->getPrimitiveSizeInBits() ==
              load->getType()->getPrimitiveSizeInBits()) {
        return stripPointerAndIntCasts(stored);
      }
      // A newer store of a different width owns the register; do not forward a
      // staler value past it.
      return v;
    }
    const auto *nestedCall = llvm::dyn_cast<llvm::CallBase>(inst);
    if (nestedCall == nullptr) {
      continue;
    }
    const llvm::Function *callee = nestedCall->getCalledFunction();
    if (callee == nullptr) {
      // An unresolved indirect call can clobber any ABI register.
      return v;
    }
    llvm::StringRef name = callee->getName();
    if (name.starts_with("notdec.partial_write.") &&
        nestedCall->arg_size() != 0 &&
        nestedCall->getArgOperand(0)->stripPointerCasts() == regGlobal) {
      return v;
    }
    const bool allowedHelper =
        name.starts_with("notdec.partial_read.") ||
        name.starts_with("notdec.partial_write.") ||
        name == "notdec.register.native_frame.keep";
    if (!callee->isIntrinsic() && !allowedHelper) {
      return v;
    }
  }
  return v;
}

// A register read is either explicitly tagged by the lifter or loads directly
// from a lifted register global.  Ordinary memory loads (object/vtable fields)
// must not be mistaken for register reads when matching the vcall shape.
bool isRegisterGlobalLoad(const llvm::LoadInst &load) {
  if (load.getMetadata("notdec.register.access") != nullptr) {
    return true;
  }
  return llvm::isa_and_nonnull<llvm::GlobalVariable>(
      load.getPointerOperand()->stripPointerCasts());
}

// A register read node is either the legacy lifted load/partial_read from a
// register global, or the local-SSA boundary value node that replaced it
// (`notdec.reg.entry` / `notdec.reg.call_out`).
struct RegisterReadNode {
  const llvm::Instruction *Inst = nullptr;
  const llvm::GlobalVariable *Global = nullptr;
};

std::optional<RegisterReadNode>
matchRegisterReadNode(const llvm::Value *value) {
  const llvm::Value *stripped = stripPointerAndIntCasts(value);
  if (auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(stripped)) {
    if (!isRegisterGlobalLoad(*load)) {
      return std::nullopt;
    }
    auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    if (global == nullptr) {
      return std::nullopt;
    }
    return RegisterReadNode{load, global};
  }
  if (auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(stripped)) {
    if (auto info = parseNativeRegisterBoundary(*call)) {
      if ((info->Kind == NativeRegisterBoundaryKind::Entry ||
           info->Kind == NativeRegisterBoundaryKind::CallOut) &&
          info->Global != nullptr) {
        return RegisterReadNode{call, info->Global};
      }
      return std::nullopt;
    }
    if (auto partial = parseNativeRegisterPartialRead(*call)) {
      if (partial->Global != nullptr) {
        return RegisterReadNode{call, partial->Global};
      }
    }
  }
  return std::nullopt;
}

// Upper bound on the number of ordinary memory loads peeled from an indirect
// call target while matching a vtable / type-slot dispatch chain.  CPython
// style dispatch needs 3 loads (`obj->ob_type`, `tp->tp_as_*`, `slot->fn`);
// 4 also covers one extra wrapper load.
constexpr unsigned MaxVcallLoadDepth = 4;

// Remove a constant offset applied to a pointer-like value (`add p, const`,
// `or p, const`, or a constant GEP) so the underlying pointer value is exposed.
const llvm::Value *stripConstantPointerOffset(const llvm::Value *value) {
  const llvm::Value *stripped = stripPointerAndIntCasts(value);
  if (const auto *binary =
          llvm::dyn_cast_or_null<llvm::BinaryOperator>(stripped)) {
    if (binary->getOpcode() == llvm::Instruction::Add ||
        binary->getOpcode() == llvm::Instruction::Or) {
      const llvm::Value *left = binary->getOperand(0);
      const llvm::Value *right = binary->getOperand(1);
      if (llvm::isa<llvm::ConstantInt>(right)) {
        return stripPointerAndIntCasts(left);
      }
      if (llvm::isa<llvm::ConstantInt>(left)) {
        return stripPointerAndIntCasts(right);
      }
    }
    return stripped;
  }
  if (const auto *gep = llvm::dyn_cast_or_null<llvm::GEPOperator>(stripped)) {
    if (gep->hasAllConstantIndices()) {
      return stripPointerAndIntCasts(gep->getPointerOperand());
    }
  }
  return stripped;
}

// Match a bounded multi-level (2..MaxVcallLoadDepth) vtable / type-slot
// dispatch whose receiver lives in a lifted register global.  The canonical
// two-level form is `load (load (reg) + const)` (including slot-0 with no
// offset); the CPython type-slot form is
// `load (load (load (reg + 8) + off1) + off2)`.
// In the V7 single-engine path the receiver read is a notdec.reg.entry /
// call_out boundary node instead of the old load @REG / partial_read @REG.
std::optional<std::pair<const llvm::Instruction *, const llvm::GlobalVariable *>>
matchBoundedVcallReceiverLoad(const llvm::CallBase &call) {
  const llvm::Value *cursor = call.getCalledOperand();
  unsigned loadDepth = 0;
  for (unsigned step = 0; step <= MaxVcallLoadDepth; ++step) {
    cursor = stripPointerAndIntCasts(cursor);
    cursor = peelSameBlockRegisterStoreLoad(cursor);
    // Reaching a register read at depth 0/1 is a plain register value or a
    // single-level struct member callback (`*(reg + off)`), not a vtable
    // dispatch; only 2..MaxVcallLoadDepth ordinary memory loads qualify.
    if (std::optional<RegisterReadNode> regRead =
            matchRegisterReadNode(cursor)) {
      if (loadDepth >= 2 && loadDepth <= MaxVcallLoadDepth) {
        return std::make_pair(regRead->Inst, regRead->Global);
      }
      return std::nullopt;
    }
    const auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(cursor);
    if (load == nullptr || isRegisterGlobalLoad(*load)) {
      return std::nullopt;
    }
    ++loadDepth;
    if (loadDepth > MaxVcallLoadDepth) {
      return std::nullopt;
    }
    // Peel the scratch register before and after removing a constant field
    // offset: the scratch may hold either the already-offset pointer
    // (`store (add vptr, 80), @RAX`) or the base pointer.
    const llvm::Value *pointer = peelSameBlockRegisterStoreLoad(
        stripPointerAndIntCasts(load->getPointerOperand()));
    cursor = stripConstantPointerOffset(pointer);
  }
  return std::nullopt;
}

// True when the receiver register still holds the value read by regLoad at the
// indirect call.  Only a same-block scan is attempted; cross-block freshness is
// covered separately by ForwardedEntry evidence in the summary.
bool isRegisterUnmodifiedBetween(const llvm::Instruction &regRead,
                                 const llvm::CallBase &call,
                                 const llvm::GlobalVariable &regGlobal) {
  if (regRead.getParent() != call.getParent()) {
    return false;
  }
  for (const llvm::Instruction *inst = regRead.getNextNode(); inst != nullptr;
       inst = inst->getNextNode()) {
    if (inst == &call) {
      return true;
    }
    if (const auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
      if (store->getPointerOperand()->stripPointerCasts() == &regGlobal) {
        return false;
      }
      continue;
    }
    const auto *nestedCall = llvm::dyn_cast<llvm::CallBase>(inst);
    if (nestedCall == nullptr) {
      continue;
    }
    const llvm::Function *callee = nestedCall->getCalledFunction();
    if (callee == nullptr) {
      // An unresolved indirect call can clobber any ABI register.
      return false;
    }
    llvm::StringRef name = callee->getName();
    if (name.starts_with("notdec.partial_write.") &&
        nestedCall->arg_size() != 0 &&
        nestedCall->getArgOperand(0)->stripPointerCasts() == &regGlobal) {
      return false;
    }
    const bool allowedHelper =
        name.starts_with("notdec.partial_read.") ||
        name.starts_with("notdec.partial_write.") ||
        name.starts_with("notdec.reg.") ||
        name == "notdec.register.native_frame.keep";
    if (!callee->isIntrinsic() && !allowedHelper) {
      return false;
    }
  }
  return false;
}

  unsigned inferTwoLevelVcallIntegerPrefix(
    const llvm::CallBase &call,
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> integerSlots) {
  std::optional<
      std::pair<const llvm::Instruction *, const llvm::GlobalVariable *>>
      matched = matchBoundedVcallReceiverLoad(call);
  if (!matched.has_value()) {
    return 0;
  }
  const llvm::Instruction *regRead = matched->first;
  const llvm::GlobalVariable *regGlobal = matched->second;

  unsigned index = 0;
  bool found = false;
  for (const NativeRegisterCallsiteSlotEvidence &slot : integerSlots) {
    if (slot.Kind == NativeRegisterCallInputSlotKind::Register &&
        slot.UnitName == regGlobal->getName()) {
      found = true;
      break;
    }
    ++index;
  }
  if (!found) {
    return 0;
  }

  const NativeRegisterCallsiteSlotEvidence &receiver = integerSlots[index];
  const bool fresh =
      isRegisterUnmodifiedBetween(*regRead, call, *regGlobal) ||
      receiver.Origin == NativeRegisterCallsiteValueOrigin::ForwardedEntry;
  if (!fresh) {
    return 0;
  }

  // Guard the whole ABI prefix: every slot before the receiver must itself be
  // real argument evidence, so the receiver cannot pull in an untouched entry
  // register and manufacture a new residual register read.
  for (unsigned k = 0; k <= index; ++k) {
    const NativeRegisterCallsiteSlotEvidence &slot = integerSlots[k];
    if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
      return 0;
    }
    const bool isEvidence =
        slot.Origin == NativeRegisterCallsiteValueOrigin::LocalDefinition ||
        slot.ExplicitCopy ||
        (slot.Origin == NativeRegisterCallsiteValueOrigin::ForwardedEntry &&
         slot.CallerInput);
    if (!isEvidence) {
      return 0;
    }
  }
  return index + 1;
}

} // namespace

void inferIndirectCallInputs(
    const NativeRegisterSummary &baseSummary,
    std::map<const llvm::CallBase *,
             std::vector<NativeRegisterCallInputSlot>> &out) {
  for (const NativeRegisterExternalCallsite &callsite :
       baseSummary.ExternalCallsites) {
    if (callsite.Call == nullptr || !callsite.Indirect ||
        callsite.Kind != NativeRegisterExternalCallsiteKind::UnknownExternal) {
      continue;
    }
    std::vector<NativeRegisterCallsiteSlotEvidence> integerSlots =
        renumberedSlotsByKind(callsite, false);
    std::vector<NativeRegisterCallsiteSlotEvidence> floatSlots =
        renumberedSlotsByKind(callsite, true);
    unsigned integerCount = localDefinitionPrefix(integerSlots);
    integerCount = std::max(
        integerCount,
        inferTwoLevelVcallIntegerPrefix(*callsite.Call, integerSlots));
    unsigned floatCount = localDefinitionPrefix(floatSlots);
    std::vector<NativeRegisterCallInputSlot> inputs;
    unsigned integerSeen = 0;
    unsigned floatSeen = 0;
    for (const NativeRegisterCallsiteSlotEvidence &slot : callsite.Slots) {
      if (slot.Float) {
        if (floatSeen++ < floatCount) {
          inputs.push_back(callInputSlot(slot));
        }
      } else if (integerSeen++ < integerCount) {
        inputs.push_back(callInputSlot(slot));
      }
    }
    if (!inputs.empty()) {
      out[callsite.Call] = std::move(inputs);
    }
  }
}

bool signatureHasReturnForRegister(const SignatureShape &shape,
                                   const RegisterUnit &unit) {
  for (const NativeSignatureSlot &slot : shape.Returns) {
    if (slot.Unit == &unit || slot.Unit->Name == unit.Name) {
      return true;
    }
  }
  return false;
}

void addConservativeUnknownReturnSlots(
    SignatureShape &shape, llvm::Type *oldReturnType,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::function<bool(llvm::StringRef)> &hasLiveReadEvidence,
    const std::function<llvm::APInt(llvm::StringRef)>
        &observedMaskForRegister) {
  auto addReturnSlot = [&](const RegisterUnit &unit, bool floatSlot) {
    if (signatureHasReturnForRegister(shape, unit)) {
      return;
    }
    llvm::APInt observedMask;
    const llvm::APInt *observedMaskPtr = nullptr;
    if (floatSlot && observedMaskForRegister) {
      observedMask = observedMaskForRegister(unit.Name);
      if (observedMask.getBitWidth() != 0 && !observedMask.isZero()) {
        observedMaskPtr = &observedMask;
      }
    }
    std::optional<NativeSignatureSlot> slot =
        floatSlot ? floatReturnSlotForUnit(unit, units, abi, observedMaskPtr)
                  : integerReturnSlotForUnit(unit, abi);
    if (slot) {
      shape.Returns.push_back(*slot);
    }
  };

  const bool oldTypeFloat =
      oldReturnType != nullptr && oldReturnType->isFloatingPointTy();
  const bool oldTypeSt0 =
      oldTypeFloat && oldReturnType->getPrimitiveSizeInBits() > 64;

  const AbiFacts::RegisterSlot *firstFloat = nullptr;
  if (!abi.FloatOutputsInOrder.empty()) {
    firstFloat = &abi.FloatOutputsInOrder.front();
  }
  const AbiFacts::RegisterSlot *firstInt = nullptr;
  if (!abi.IntegerOutputsInOrder.empty()) {
    firstInt = &abi.IntegerOutputsInOrder.front();
  }
  const RegisterUnit *st0 = unitByName(units, "ST0");

  // Floating returns and integer returns are mutually exclusive in the
  // conservative model.  XMM0 is the ordinary SSE return; ST0 is only used
  // when there is explicit x87 return evidence.
  if (!oldTypeSt0 && firstFloat != nullptr &&
      (oldTypeFloat || hasLiveReadEvidence(firstFloat->UnitName))) {
    if (const RegisterUnit *unit = unitByName(units, firstFloat->UnitName)) {
      addReturnSlot(*unit, true);
      return;
    }
  }
  if (st0 != nullptr && (oldTypeSt0 || hasLiveReadEvidence("ST0"))) {
    addReturnSlot(*st0, true);
    return;
  }

  // Integer return: RAX is the first output; RDX is treated as a clobber
  // unless a trusted prototype explicitly says otherwise.  For direct unknown
  // externals this matches SysV practice; indirect calls use the same policy.
  for (const std::string &name : abi.OutputsInOrder) {
    if (isFloatAbiOutputUnit(abi, name)) {
      continue;
    }
    if (isLikelyNonReturnIntegerAbiOutput(abi, name)) {
      break;
    }
    const bool isFirstInt = firstInt != nullptr && name == firstInt->UnitName;
    const bool needed =
        isFirstInt ? ((oldReturnType != nullptr &&
                       !oldReturnType->isVoidTy()) ||
                      hasLiveReadEvidence(name))
                   : hasLiveReadEvidence(name);
    if (!needed) {
      continue;
    }
    if (const RegisterUnit *unit = unitByName(units, name)) {
      addReturnSlot(*unit, false);
    }
  }
}

void addIndirectCallsiteShapes(
    SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi) {
  auto addIndirectInputParams = [&](llvm::CallBase *call,
                                    SignatureShape &shape) {
    if (!shape.Params.empty()) {
      return;
    }
    auto inputIt = state.IndirectCallInputs.find(call);
    if (inputIt == state.IndirectCallInputs.end()) {
      // 证据机制成立的前提：真实参要么是调用点前显式写进实参寄存器
      // （LocalDefinition），要么是入口透传（ForwardedEntry）。两者都没有时，
      // 寄存器里只是调用者对 caller-saved 寄存器的残留，把 6 个 ABI 入参寄存器
      // 全当实参只会在调用点凭空造出 5 个 unknown（lighttpd plugins_call_init
      // 那类，最后以寄存器读形式保留，见 entryRangeInput 的闸门）。所以无证据就不加形参。
      return;
    }
    for (const NativeRegisterCallInputSlot &input : inputIt->second) {
      if (std::optional<NativeSignatureSlot> slot =
              makeSignatureSlotForCallInput(input, units,
                                            call->getContext())) {
        shape.Params.push_back(*slot);
      }
    }
  };

  // 只丢弃返回值/void 的间接调用不会出现在 ReturnHelpers / RangeReturnHelpers
  // 里，但它们的入参证据同样有效（hexx64 FUN_2e83c0 里 `callui(24,4,arg,&ap)`
  // 就是这样丢掉了全部实参）。先为所有有入参证据的间接调用建 shape，后面两个
  // 循环再补返回值。
  for (const auto &[call, inputs] : state.IndirectCallInputs) {
    if (call == nullptr || call->getParent() == nullptr ||
        call->getCalledFunction() != nullptr) {
      continue;
    }
    llvm::CallBase *mutableCall = const_cast<llvm::CallBase *>(call);
    if (state.IndirectCallShapes.count(mutableCall) != 0) {
      continue;
    }
    SignatureShape &shape = state.IndirectCallShapes[mutableCall];
    addIndirectInputParams(mutableCall, shape);
  }

  for (const auto &[call, helpers] : state.ReturnHelpers) {
    if (call == nullptr || call->getParent() == nullptr ||
        call->getCalledFunction() != nullptr) {
      continue;
    }
    SignatureShape &shape = state.IndirectCallShapes[call];
    addIndirectInputParams(call, shape);
    for (const auto &[name, helper] : helpers) {
      if (helper == nullptr || helper->use_empty()) {
        continue;
      }
      const RegisterUnit *unit = unitByName(units, name);
      if (unit != nullptr && !signatureHasReturnForRegister(shape, *unit)) {
        shape.Returns.push_back(integerSignatureSlot(*unit));
      }
    }
  }

  for (const auto &[call, helpers] : state.RangeReturnHelpers) {
    if (call == nullptr || call->getParent() == nullptr ||
        call->getCalledFunction() != nullptr) {
      continue;
    }
    SignatureShape &shape = state.IndirectCallShapes[call];
    addIndirectInputParams(call, shape);
    // RangeReturnHelpers are generated for every ABI output register after an
    // analyzable call, including outputs that are never read.  An indirect
    // callee is unknown, so apply the same conservative single-class return
    // policy as direct unknown externals: old call return type first, then
    // live post-call reads, but never promote every live ABI output into a
    // multi-register aggregate.
    auto hasLiveReadEvidence = [&](llvm::StringRef name) {
      for (const RangeReturnHelper &helper : helpers) {
        if (helper.Helper == nullptr || helper.Helper->use_empty()) {
          continue;
        }
        auto unitIt = units.find(helper.Range.Global);
        if (unitIt != units.end() && unitIt->second.Name == name) {
          return true;
        }
      }
      return false;
    };
    addConservativeUnknownReturnSlots(shape, call->getType(), units, abi,
                                      hasLiveReadEvidence);
  }
}

namespace {

// 纯跳板判据：单块、恰好一条 tail call + ret（允许 dbg intrinsic），没有别的
// 指令。命中时返回那条 tail call。
llvm::CallInst *pureForwarderCall(llvm::Function &function) {
  if (function.isDeclaration() || function.isIntrinsic()) {
    return nullptr;
  }
  if (function.size() != 1) {
    return nullptr;
  }
  llvm::CallInst *forwarded = nullptr;
  for (llvm::Instruction &inst : function.getEntryBlock()) {
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
      if (!call->isTailCall() || forwarded != nullptr) {
        return nullptr;
      }
      forwarded = call;
      continue;
    }
    if (llvm::isa<llvm::ReturnInst>(inst) ||
        llvm::isa<llvm::DbgInfoIntrinsic>(inst)) {
      continue;
    }
    return nullptr;
  }
  return forwarded;
}

bool isStackKind(NativeSignatureSlotKind kind) {
  return kind == NativeSignatureSlotKind::IntegerStack ||
         kind == NativeSignatureSlotKind::FloatStack;
}

// 同槽判据：寄存器槽看 unit + 位段，栈槽看 space/offset/size。
bool sameSignatureSlot(const NativeSignatureSlot &lhs,
                       const NativeSignatureSlot &rhs) {
  if (lhs.Kind != rhs.Kind) {
    return false;
  }
  if (isStackKind(lhs.Kind)) {
    return lhs.StackSpace == rhs.StackSpace &&
           lhs.StackOffset == rhs.StackOffset &&
           lhs.StackSize == rhs.StackSize;
  }
  return lhs.Unit == rhs.Unit && lhs.OffsetBits == rhs.OffsetBits &&
         lhs.SizeBits == rhs.SizeBits;
}

bool sameSignatureSlots(llvm::ArrayRef<NativeSignatureSlot> lhs,
                        llvm::ArrayRef<NativeSignatureSlot> rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (size_t index = 0; index < lhs.size(); ++index) {
    if (!sameSignatureSlot(lhs[index], rhs[index])) {
      return false;
    }
  }
  return true;
}

} // namespace

// builder 之前收集纯跳板：函数体 = 单条 tail call + ret。
//
// 目标可以是声明（`jmp qfree@plt` → 未知外部），也可以是内部函数（`jmp` 到
// 本模块里的另一个函数）。以前只收声明，内部目标的跳板完全不进 forwarder
// 机制：返回槽拿不到目标的返回，`ret` 只能绑定目标调用后的占位 → 返回值丢失
// （hexx64 FUN_1f06b0 这类 `jmp` 到内部函数的跳板）。
//
// 链式跳板（`jmp` → `jmp` → …）解析到最终目标，环直接放弃。
void collectForwarderTargets(llvm::Module &module,
                             SignatureRewriteState &state) {
  std::map<llvm::Function *, llvm::Function *> direct;
  for (llvm::Function &function : module) {
    llvm::CallInst *forwarded = pureForwarderCall(function);
    if (forwarded == nullptr) {
      continue;
    }
    llvm::Function *target = forwarded->getCalledFunction();
    if (target == nullptr) {
      // 间接尾调用没有 callee Function 对象，返回通道由
      // propagateIndirectTailCallReturns 按调用点 shape 处理。
      continue;
    }
    direct.emplace(&function, target);
  }
  for (const auto &[forwarder, target] : direct) {
    llvm::Function *ultimate = target;
    std::set<llvm::Function *> seen{forwarder};
    while (direct.count(ultimate) != 0) {
      if (!seen.insert(ultimate).second) {
        ultimate = nullptr;
        break;
      }
      ultimate = direct.find(ultimate)->second;
    }
    if (ultimate == nullptr) {
      continue;
    }
    if (std::getenv("NOTDEC_TRACE_FORWARDERS") != nullptr) {
      llvm::errs() << "trace-forwarder: " << forwarder->getName() << " -> @"
                   << ultimate->getName()
                   << (ultimate == target ? "" : " (via chain)") << '\n';
    }
    state.ForwarderTargets.emplace(forwarder, ultimate);
  }
}

// 纯跳板（单条 tail call + ret）的返回槽必须落在目标的返回槽上：跳板只是把
// 目标的 ABI 输出原样交回，签名应当与目标一致。否则目标的调用后值没有通道，
// 跳板的 ret 只能落 notdec.unknown（return_binding_uses_clobber_value）。
//
// 两个方向：
//   1. 目标是声明：跳板是目标返回侧的**唯一证据来源**（声明没有函数体），把跳板
//      观察到的返回槽并进目标声明。
//   2. 跳板自己：尾调用返回后直接回到跳板的调用者，所以**跳板的返回槽就是目标
//      的返回槽**（和 propagateIndirectTailCallReturns 的定义式相同）。目标有
//      返回槽时直接复制过来，覆盖跳板按自己调用者的 LiveOut 推出来的那份——
//      后者只会更窄，或者被中段 mask（setcc 族）污染。
void propagateForwarderReturns(
    llvm::Module &module, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    NativeRegisterEliminationSummary &summary) {
  (void)units;
  // 按 module 顺序遍历：state.ForwarderTargets 以 Function* 为 key，直接遍历它
  // 会让"并进目标声明的返回槽顺序"取决于堆布局（IR 文本不稳定）。
  std::vector<std::pair<llvm::Function *, llvm::Function *>> orderedForwarders;
  for (llvm::Function &function : module) {
    auto it = state.ForwarderTargets.find(&function);
    if (it != state.ForwarderTargets.end()) {
      orderedForwarders.emplace_back(it->first, it->second);
    }
  }
  // 不按 "ABI 输出寄存器" 过滤：对未知外部函数而言，"该寄存器是返回值" 等价于
  // "调用后这个寄存器里有调用者会读的值"，建模成返回槽就是给它一个接口值；过滤
  // 掉非 ABI 输出的部分只会把这些位重新变回 unknown（实测 246 -> 375）。
  for (const auto &[forwarder, target] : orderedForwarders) {
    if (!target->isDeclaration() || target->isIntrinsic()) {
      // 目标有函数体：它自己的 summary 已经给出返回槽（下一步按目标复制）。
      // intrinsic 不参与签名重写，不能给它加返回槽。
      continue;
    }
    auto forwarderIt = state.Shapes.find(forwarder);
    if (forwarderIt == state.Shapes.end() ||
        forwarderIt->second.Returns.empty()) {
      continue;
    }
    // 目标已有显式原型（typed return / noreturn）时以原型为准，不再补槽。
    if (state.ExternalPrototypes != nullptr) {
      const KnownExternalPrototype *known =
          knownExternalPrototype(*state.ExternalPrototypes, target->getName());
      if (known != nullptr && (known->TypedReturn || known->NoReturn)) {
        continue;
      }
    }
    auto targetIt = state.Shapes.try_emplace(target).first;
    bool changed = false;
    for (const NativeSignatureSlot &slot : forwarderIt->second.Returns) {
      if (slot.Unit == nullptr) {
        continue;
      }
      if (slot.Kind != NativeSignatureSlotKind::IntegerRegister &&
          slot.Kind != NativeSignatureSlotKind::FloatRegister) {
        continue;
      }
      if (signatureHasReturnForRegister(targetIt->second, *slot.Unit)) {
        continue;
      }
      targetIt->second.Returns.push_back(slot);
      ++summary.ForwarderReturnSlots;
      changed = true;
    }
    if (changed) {
      ++summary.ForwardersDetected;
    }
  }
  // 跳板自己的返回槽跟着目标走。只对内部目标做：目标有函数体时它的 summary
  // 是权威的，跳板返回的就是目标调用后的值（尾调用直接回到跳板的调用者）。
  for (const auto &[forwarder, target] : orderedForwarders) {
    if (target->isDeclaration()) {
      // 声明目标的返回槽是"调用点证据 + 保守补槽"推出来的（未知外部可能带
      // 8 个 i64 槽），不是目标的真实返回；复制过来会把整族 deleter 跳板
      // 撑成 8 返回字段，反而和间接调用点的类型不一致。声明目标沿用上面的
      // 证据方向就够了。
      continue;
    }
    auto targetIt = state.Shapes.find(target);
    if (targetIt == state.Shapes.end() || targetIt->second.Returns.empty()) {
      continue;
    }
    // 只在跳板本来就有 shape 时才覆盖：shape 不存在的跳板，它的调用点在
    // builder 阶段没收集过实参绑定（shapeForCall 为空），事后给它造一个新类型
    // 会让那些调用点保留旧实参列表 → 调用元数和形参对不上（opaque pointer 下
    // 验证器发现不了）。宁可不修返回槽，也不要造出错误的调用点。
    auto forwarderIt = state.Shapes.find(forwarder);
    if (forwarderIt == state.Shapes.end()) {
      continue;
    }
    if (sameSignatureSlots(forwarderIt->second.Returns,
                           targetIt->second.Returns)) {
      continue;
    }
    forwarderIt->second.Returns = targetIt->second.Returns;
    ++summary.ForwarderReturnCopies;
  }
}

// 间接尾调用的返回通道。尾调用（`tail call %p()`）返回后直接回到本函数的
// 调用者，所以本函数的返回槽就是这条调用的返回槽：caller 的
// shape.Returns 是"调用者会观察的寄存器"，尾调用执行完之后这些寄存器的值
// 就是 callee 留下的值。间接调用没有 callee Function 对象，签名表
// （IndirectCallShapes）按调用指令指针存，这里把 caller 的 ABI 输出返回槽
// 补到调用点的 shape 上，签名重写后调用点就能把 callee 的返回值接出来。
//
// 边界（都会让这条修法失效，必须保守跳过）：
//   - 只增补已经存在的 IndirectCallShapes 条目：凭空建一个只有 Returns 的
//     shape 会让重写拿不到 Params，把实参全部丢掉。
//   - 只补 ABI 输出寄存器：未知间接 callee 只按 ABI 承诺返回值；callee-saved
//     寄存器的值来自调用者入口（ABI 保证保留），不是 callee 返回的。
//   - 已知 void/typed 原型、noreturn 的目标不在这一步处理（这里只看间接调用，
//     直接目标的返回槽由 callee 自己的 shape / propagateForwarderReturns 负责）。
void propagateIndirectTailCallReturns(
    llvm::Module &module, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, NativeRegisterEliminationSummary &summary) {
  (void)units;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto callerShapeIt = state.Shapes.find(&function);
    if (callerShapeIt == state.Shapes.end() ||
        callerShapeIt->second.Returns.empty()) {
      continue;
    }
    const SignatureShape &callerShape = callerShapeIt->second;
    for (llvm::BasicBlock &block : function) {
      if (!llvm::isa<llvm::ReturnInst>(block.getTerminator())) {
        continue;
      }
      for (llvm::Instruction &inst : block) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr || !call->isTailCall() ||
            call->getCalledFunction() != nullptr) {
          continue;
        }
        auto callsiteShapeIt = state.IndirectCallShapes.find(call);
        if (callsiteShapeIt == state.IndirectCallShapes.end()) {
          ++summary.IndirectTailCallNoShape;
          continue;
        }
        SignatureShape &callsiteShape = callsiteShapeIt->second;
        for (const NativeSignatureSlot &slot : callerShape.Returns) {
          if (slot.Unit == nullptr) {
            continue;
          }
          if (slot.Kind != NativeSignatureSlotKind::IntegerRegister &&
              slot.Kind != NativeSignatureSlotKind::FloatRegister) {
            continue;
          }
          if (abi.Outputs.count(slot.Unit->Name) == 0) {
            continue;
          }
          if (abi.Unaffected.count(slot.Unit->Name) != 0) {
            continue;
          }
          if (signatureHasReturnForRegister(callsiteShape, *slot.Unit)) {
            continue;
          }
          callsiteShape.Returns.push_back(slot);
          ++summary.IndirectTailCallReturnSlots;
        }
      }
    }
  }
}

void addLiveExternalReturns(
    llvm::Module &module, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes) {
  // 收集有返回占位的调用点。不能直接遍历 ReturnHelpers/RangeReturnHelpers
  // （std::map<CallBase*>，顺序随堆布局），也不能遍历 std::set<CallBase*>：
  // 同一个外部 callee 的返回槽是按调用点顺序追加的，顺序一变返回结构体字段
  // 和后续取值的编号就会漂移。按 module/指令顺序收集，保证同一 IR 上稳定。
  std::set<llvm::CallBase *> wantedCalls;
  for (const auto &[call, helpers] : state.ReturnHelpers) {
    (void)helpers;
    wantedCalls.insert(call);
  }
  for (const auto &[call, helpers] : state.RangeReturnHelpers) {
    (void)helpers;
    wantedCalls.insert(call);
  }
  std::vector<llvm::CallBase *> calls;
  for (llvm::Function &function : module) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && wantedCalls.count(call) != 0) {
        calls.push_back(call);
      }
    }
  }

  for (llvm::CallBase *call : calls) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr || !callee->isDeclaration()) {
      continue;
    }
    auto shapeIt = state.Shapes.try_emplace(callee).first;
    auto rangeHelpersIt = state.RangeReturnHelpers.find(call);
    auto hasAnyRangeHelper = [&](llvm::StringRef name) {
      if (rangeHelpersIt == state.RangeReturnHelpers.end()) {
        return false;
      }
      for (const RangeReturnHelper &helper : rangeHelpersIt->second) {
        auto unitIt = units.find(helper.Range.Global);
        if (unitIt != units.end() && unitIt->second.Name == name) {
          return true;
        }
      }
      return false;
    };
    // 读证据：只有"调用后状态"占位被实际读取（有 use）才算。第一遍对每个
    // ABI 输出寄存器都会生成占位（callRangeValue），没被读的占位只是死值，
    // 不能当成"该寄存器是返回寄存器"的证据。
    auto hasLiveReadEvidence = [&](llvm::StringRef name) {
      if (rangeHelpersIt == state.RangeReturnHelpers.end()) {
        return false;
      }
      for (const RangeReturnHelper &helper : rangeHelpersIt->second) {
        if (helper.Helper == nullptr || helper.Helper->use_empty()) {
          continue;
        }
        auto unitIt = units.find(helper.Range.Global);
        if (unitIt != units.end() && unitIt->second.Name == name) {
          return true;
        }
      }
      return false;
    };
    const KnownExternalPrototype *known =
        knownExternalPrototype(prototypes, callee->getName());
    // arity 推断产物（MaxReturnRegisters = UINT_MAX，见
    // inferUnknownExternalCallsiteShapes）没有可信返回形状，返回槽推断和
    // 完全未知外部走同一套保守规则；只有内置/JSON 原型才按
    // MaxReturnRegisters 上限补槽。
    const bool trustedReturns =
        known != nullptr &&
        known->MaxReturnRegisters != std::numeric_limits<unsigned>::max();
    const std::optional<unsigned> maxReturnRegisters =
        trustedReturns
            ? std::optional<unsigned>(known->NoReturn ? 0
                                                      : known->MaxReturnRegisters)
            : std::nullopt;

    // A typed return is the complete trusted prototype.  Post-call register
    // placeholders are clobber bookkeeping and must not append RAX (or another
    // ABI output) to an explicitly selected XMM/ST0 return.
    if (known != nullptr && known->TypedReturn) {
      continue;
    }

    auto addReturnSlot = [&](const RegisterUnit &unit, bool floatSlot) {
      if (signatureHasReturnForRegister(shapeIt->second, unit)) {
        return;
      }
      std::optional<NativeSignatureSlot> slot =
          floatSlot ? floatReturnSlotForUnit(unit, units, abi)
                    : integerReturnSlotForUnit(unit, abi);
      if (slot) {
        shapeIt->second.Returns.push_back(*slot);
      }
    };

    if (trustedReturns) {
      unsigned returnIndex = 0;
      for (const std::string &name : abi.OutputsInOrder) {
        if (returnIndex >= *maxReturnRegisters) {
          break;
        }
        if (!hasAnyRangeHelper(name)) {
          ++returnIndex;
          continue;
        }
        const RegisterUnit *unit = unitByName(units, name);
        if (unit != nullptr) {
          addReturnSlot(*unit, isFloatAbiOutputUnit(abi, name));
        }
        ++returnIndex;
      }
      continue;
    }

    // 未知外部（含 arity 推断产物）：SysV 下普通函数返回要么走整型
    // （RAX，结构体可带 RDX 等），要么走浮点（XMM0 或 x87 ST0），浮点
    // 返回和整型返回互斥，保守只取一类。具体规则见
    // addConservativeUnknownReturnSlots()。
    addConservativeUnknownReturnSlots(shapeIt->second, call->getType(), units,
                                      abi, hasLiveReadEvidence);
  }
}

bool isDirectSummaryClobberValue(const llvm::Value *value) {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
  if (call == nullptr) {
    return false;
  }
  llvm::Function *callee = call->getCalledFunction();
  return callee != nullptr &&
         callee->getName().starts_with("notdec.register.summary_clobber");
}

unsigned classifyValueSources(
    const llvm::Value *value,
    llvm::SmallPtrSetImpl<const llvm::Value *> &visiting) {
  if (value == nullptr || !visiting.insert(value).second) {
    return 0;
  }
  if (llvm::isa<llvm::PoisonValue>(value) ||
      llvm::isa<llvm::UndefValue>(value)) {
    return SourceUnknown;
  }
  if (isDirectSummaryClobberValue(value)) {
    return SourceClobber;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr &&
        (isNotDecOpaqueUnknownName(callee->getName()) ||
         callee->getName().starts_with("notdec.register.vararg_unknown."))) {
      return SourceUnknown;
    }
    return SourceReal;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return classifyValueSources(select->getTrueValue(), visiting) |
           classifyValueSources(select->getFalseValue(), visiting);
  }
  auto *user = llvm::dyn_cast<llvm::User>(value);
  if (user != nullptr &&
      (llvm::isa<llvm::PHINode>(user) || llvm::isa<llvm::CastInst>(user) ||
       llvm::isa<llvm::UnaryOperator>(user) ||
       llvm::isa<llvm::BinaryOperator>(user))) {
    unsigned sources = 0;
    for (const llvm::Use &operand : user->operands()) {
      sources |= classifyValueSources(operand.get(), visiting);
    }
    return sources;
  }
  return SourceReal;
}

unsigned classifyValueSources(const llvm::Value *value) {
  llvm::SmallPtrSet<const llvm::Value *, 16> visiting;
  return classifyValueSources(value, visiting);
}

bool mayDependOnSummaryClobberValue(const llvm::Value *value) {
  return (classifyValueSources(value) & SourceClobber) != 0;
}

unsigned
callsiteBoundArgPrefix(const std::vector<CallArgStoreBinding> &bindings) {
  unsigned prefix = 0;
  for (const CallArgStoreBinding &binding : bindings) {
    if (binding.Index != prefix) {
      break;
    }
    // A clobber helper means the register only came from a previous call's
    // caller-clobbered state.  It is not strong evidence that this call really
    // has that ABI argument.
    if (mayDependOnSummaryClobberValue(binding.RegisterValue)) {
      break;
    }
    ++prefix;
  }
  return prefix;
}

void refineIndirectCallsiteParamShapes(SignatureRewriteState &state) {
  for (auto &[call, shape] : state.IndirectCallShapes) {
    if (call == nullptr || call->getParent() == nullptr || shape.VarArg) {
      continue;
    }
    auto bindingsIt = state.CallArgs.find(call);
    unsigned finalArity = bindingsIt == state.CallArgs.end()
                              ? 0
                              : callsiteBoundArgPrefix(bindingsIt->second);
    if (finalArity < shape.Params.size()) {
      shape.Params.resize(finalArity);
    }
    if (bindingsIt == state.CallArgs.end()) {
      continue;
    }
    bindingsIt->second.erase(
        std::remove_if(bindingsIt->second.begin(), bindingsIt->second.end(),
                       [&](const CallArgStoreBinding &binding) {
                         return binding.Index >= finalArity;
                       }),
        bindingsIt->second.end());
  }
}

void refineInternalStackParamShapes(SignatureRewriteState &state) {
  for (auto &[function, shape] : state.Shapes) {
    if (function == nullptr || function->isDeclaration()) {
      continue;
    }
    auto firstStack = std::find_if(
        shape.Params.begin(), shape.Params.end(),
        [](const NativeSignatureSlot &slot) {
          return slot.Kind == NativeSignatureSlotKind::IntegerStack;
        });
    if (firstStack == shape.Params.end()) {
      continue;
    }

    unsigned finalArity = shape.Params.size();
    bool hasDirectCall = false;
    bool hasTailCall = false;
    for (auto &[call, bindings] : state.CallArgs) {
      if (call == nullptr || call->getCalledFunction() != function) {
        continue;
      }
      hasDirectCall = true;
      if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
          callInst != nullptr && callInst->isTailCall()) {
        hasTailCall = true;
      }
      finalArity = std::min(finalArity, callsiteBoundArgPrefix(bindings));
    }
    if (!hasDirectCall || finalArity >= shape.Params.size()) {
      continue;
    }
    // Tail jumps preserve the caller's incoming stack slots.  Propagated
    // wrapper stack params are likewise authoritative even though their own
    // caller may be a normal call.
    bool hasPreservedParam =
        std::any_of(shape.Params.begin(), shape.Params.end(),
                    [](const NativeSignatureSlot &slot) {
                      return slot.PreserveParam && isStackSignatureSlot(slot);
                    });
    if (hasTailCall || hasPreservedParam) {
      continue;
    }
    shape.Params.resize(finalArity);
    for (auto &[call, bindings] : state.CallArgs) {
      if (call == nullptr || call->getCalledFunction() != function) {
        continue;
      }
      bindings.erase(std::remove_if(bindings.begin(), bindings.end(),
                                    [&](const CallArgStoreBinding &binding) {
                                      return binding.Index >= finalArity;
                                    }),
                     bindings.end());
    }
  }
}

void markSignatureCallArgStores(SignatureRewriteState &state,
                                NativeRegisterEliminationSummary &summary) {
  for (const auto &[call, bindings] : state.CallArgs) {
    (void)call;
    for (const CallArgStoreBinding &binding : bindings) {
      if (binding.Store != nullptr &&
          state.StoresToErase.insert(binding.Store).second) {
        ++summary.CallArgStoresMarked;
      }
    }
  }
}

std::map<llvm::Function *, SignatureShape> buildInitialSignatureShapes(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<llvm::Function *, FunctionSummaryFacts> &summaryFacts,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes,
    bool abiForAllFunctions, const std::set<std::string> *forcedExternal,
    const std::set<std::string> *forcedInternal,
    const std::map<std::string, NativeSignaturePin> *pinnedSignatures,
    bool allowMidRegisterParams) {
  std::map<llvm::Function *, SignatureShape> shapes;
  for (llvm::Function &function : module) {
    // 内置 intrinsic（notdec.register.* 命名空间 + 历史前缀）不参与签名重写，
    // 也就不会在调用点生成 summary_clobber 占位。
    if (function.isIntrinsic() ||
        function.getName().starts_with("notdec.register.") ||
        isNativeRegisterBoundaryName(function.getName()) ||
        isNotDecOpaqueUnknownName(function.getName()) ||
        isNativeRegisterValueRangeName(function.getName()) ||
        isNativeRegisterPartialReadName(function.getName()) ||
        isNativeRegisterPartialWriteName(function.getName())) {
      continue;
    }
    const KnownExternalPrototype *known =
        function.isDeclaration()
            ? nullptr
            : knownExternalPrototype(prototypes, function.getName());
    SignatureShape shape =
        function.isDeclaration() || (known != nullptr && known->VarArg)
            ? shapeForKnownExternal(function, units, abi, prototypes)
            : shapeForInternalFunction(
                  function, units, summaryFacts, abi,
                  abiConventionFor(function, abiForAllFunctions,
                                   forcedExternal, forcedInternal),
                  allowMidRegisterParams);
    if (pinnedSignatures != nullptr) {
      auto pinnedIt = pinnedSignatures->find(function.getName().str());
      if (pinnedIt != pinnedSignatures->end()) {
        // 用户钉死的签名：参数/返回槽完全按声明来，不再看 summary 推断。
        SignatureShape pinnedShape;
        pinnedShape.VarArg = shape.VarArg;
        pinnedShape.MaxArgs = shape.MaxArgs;
        for (const NativeRegisterSlotSpec &spec : pinnedIt->second.Params) {
          if (std::optional<NativeSignatureSlot> slot =
                  explicitRegisterSlot(spec, units, module)) {
            pinnedShape.Params.push_back(*slot);
          }
        }
        for (const NativeRegisterSlotSpec &spec : pinnedIt->second.Returns) {
          if (std::optional<NativeSignatureSlot> slot =
                  explicitRegisterSlot(spec, units, module)) {
            pinnedShape.Returns.push_back(*slot);
          }
        }
        shape = std::move(pinnedShape);
      }
    }
    if (!shape.Params.empty() || !shape.Returns.empty() || shape.VarArg) {
      shapes.emplace(&function, std::move(shape));
    }
  }
  return shapes;
}

bool isStackSignatureSlot(const NativeSignatureSlot &slot) {
  return slot.Kind == NativeSignatureSlotKind::IntegerStack ||
         slot.Kind == NativeSignatureSlotKind::FloatStack;
}

bool sameStackSignatureSlot(const NativeSignatureSlot &lhs,
                            const NativeSignatureSlot &rhs) {
  return lhs.StackSpace == rhs.StackSpace &&
         lhs.StackOffset == rhs.StackOffset &&
         lhs.StackSize == rhs.StackSize;
}

void propagateTailCallStackParams(llvm::Module &module,
                                  SignatureRewriteState &state) {
  bool changed = true;
  while (changed) {
    changed = false;
    for (llvm::Function &caller : module) {
      if (caller.isDeclaration()) {
        continue;
      }
      auto callerIt = state.Shapes.find(&caller);
      if (callerIt == state.Shapes.end()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(caller)) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr || !call->isTailCall()) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr || callee == &caller) {
          continue;
        }
        auto calleeIt = state.Shapes.find(callee);
        if (calleeIt == state.Shapes.end()) {
          continue;
        }
        for (const NativeSignatureSlot &calleeSlot : calleeIt->second.Params) {
          if (!isStackSignatureSlot(calleeSlot)) {
            continue;
          }
          auto existing = std::find_if(
              callerIt->second.Params.begin(), callerIt->second.Params.end(),
              [&](const NativeSignatureSlot &slot) {
                return isStackSignatureSlot(slot) &&
                       sameStackSignatureSlot(slot, calleeSlot);
              });
          if (existing != callerIt->second.Params.end()) {
            if (!existing->PreserveParam) {
              existing->PreserveParam = true;
              changed = true;
            }
            continue;
          }
          NativeSignatureSlot propagated = calleeSlot;
          propagated.PreserveParam = true;
          callerIt->second.Params.push_back(std::move(propagated));
          changed = true;
        }
      }
    }
  }
}

const SignatureShape *shapeForCall(const SignatureRewriteState &state,
                                   const llvm::CallBase &call) {
  if (llvm::Function *callee = call.getCalledFunction()) {
    auto shapeIt = state.Shapes.find(callee);
    return shapeIt == state.Shapes.end() ? nullptr : &shapeIt->second;
  }
  auto shapeIt =
      state.IndirectCallShapes.find(const_cast<llvm::CallBase *>(&call));
  return shapeIt == state.IndirectCallShapes.end() ? nullptr : &shapeIt->second;
}

llvm::Value *extractReturnRange(llvm::IRBuilder<> &builder,
                                const SignatureShape &shape, llvm::Value &call,
                                const RegisterRangeKey &range);

llvm::Value *buildReturnValue(llvm::IRBuilder<> &builder,
                              const SignatureShape &shape,
                              const std::vector<llvm::Value *> &values);

bool runPostRewriteInstCombine(llvm::Module &module) {
  llvm::LoopAnalysisManager loopAnalysis;
  llvm::FunctionAnalysisManager functionAnalysis;
  llvm::CGSCCAnalysisManager cgsccAnalysis;
  llvm::ModuleAnalysisManager moduleAnalysis;

  llvm::PassBuilder builder;
  builder.registerModuleAnalyses(moduleAnalysis);
  builder.registerCGSCCAnalyses(cgsccAnalysis);
  builder.registerFunctionAnalyses(functionAnalysis);
  builder.registerLoopAnalyses(loopAnalysis);
  builder.crossRegisterProxies(loopAnalysis, functionAnalysis, cgsccAnalysis,
                               moduleAnalysis);

  if (const char *dumpDir = std::getenv("NOTDEC_DUMP_PREINST")) {
    static unsigned dumpCounter = 0;
    std::string path = std::string(dumpDir) + "/preinst_" +
                       std::to_string(dumpCounter++) + ".ll";
    std::error_code ec;
    llvm::raw_fd_ostream out(path, ec);
    if (!ec) {
      module.print(out, nullptr);
    }
  }
  llvm::FunctionPassManager functionPasses;
  functionPasses.addPass(llvm::InstCombinePass());
  functionPasses.addPass(llvm::SimplifyCFGPass());
  bool changed = false;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      llvm::PreservedAnalyses preserved =
          functionPasses.run(function, functionAnalysis);
      changed |= !preserved.areAllPreserved();
    }
  }
  return changed;
}

} // namespace notdec::bin2llvm
