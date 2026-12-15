#include "notdec-bin2llvm/link/NativeAddressResolver.h"

#include <utility>

namespace notdec::bin2llvm {

void NativeAddressResolver::addInternalFunction(uint64_t entry,
                                                std::string llvmName,
                                                bool isRuntimeGlue) {
  InternalFunctions_[entry] = InternalFunctionEntry{std::move(llvmName),
                                                    isRuntimeGlue};
  if (isRuntimeGlue) {
    RuntimeGlueAddresses_.insert(entry);
  }
}

void NativeAddressResolver::addExternalPltStub(uint64_t stubVA,
                                               std::string llvmName) {
  ExternalPltStubs_[stubVA] = std::move(llvmName);
}

void NativeAddressResolver::addPcThunk(uint64_t entry, std::string regName) {
  PcThunks_[entry] = std::move(regName);
}

void NativeAddressResolver::addIndirectExternalFunctionSlot(
    uint64_t slotVA, std::string llvmName, bool isRelroImmutable) {
  IndirectExternalFunctionSlots_[slotVA] = std::move(llvmName);
  if (!isRelroImmutable) {
    return;
  }
  RelocatedInternalFunctionSlots_[slotVA] =
      RelocatedSlotEntry{IndirectExternalFunctionSlots_[slotVA], true};
}

void NativeAddressResolver::addRelocatedInternalFunctionSlot(
    uint64_t slotVA, std::string llvmName, bool isRelroImmutable) {
  RelocatedInternalFunctionSlots_[slotVA] =
      RelocatedSlotEntry{std::move(llvmName), isRelroImmutable};
}

void NativeAddressResolver::addCopyExternalDataSlot(uint64_t slotVA,
                                                    std::string llvmName) {
  CopyExternalDataSlots_[slotVA] = std::move(llvmName);
}

void NativeAddressResolver::addGotExternalDataSlot(uint64_t slotVA,
                                                   std::string llvmName) {
  GotExternalDataSlots_[slotVA] = std::move(llvmName);
}

void NativeAddressResolver::addTextRelocationAddress(uint64_t va) {
  TextRelocationAddresses_.insert(va);
}

void NativeAddressResolver::markRuntimeGlueAddress(uint64_t va) {
  RuntimeGlueAddresses_.insert(va);
}

bool NativeAddressResolver::empty() const {
  return InternalFunctions_.empty() && ExternalPltStubs_.empty() &&
         PcThunks_.empty() && IndirectExternalFunctionSlots_.empty() &&
         RelocatedInternalFunctionSlots_.empty() &&
         CopyExternalDataSlots_.empty() && GotExternalDataSlots_.empty() &&
         TextRelocationAddresses_.empty() && RuntimeGlueAddresses_.empty();
}

bool NativeAddressResolver::isRuntimeGlueAddress(uint64_t va) const {
  if (RuntimeGlueAddresses_.find(va) != RuntimeGlueAddresses_.end()) {
    return true;
  }
  auto it = InternalFunctions_.find(va);
  return it != InternalFunctions_.end() && it->second.IsRuntimeGlue;
}

bool NativeAddressResolver::isPcThunk(uint64_t va) const {
  return PcThunks_.find(va) != PcThunks_.end();
}

bool NativeAddressResolver::isRelroImmutableSlot(uint64_t slotVA) const {
  auto it = RelocatedInternalFunctionSlots_.find(slotVA);
  return it != RelocatedInternalFunctionSlots_.end() &&
         it->second.IsRelroImmutable;
}

ResolvedCallTarget
NativeAddressResolver::resolveDirectCall(uint64_t targetVA) const {
  ResolvedCallTarget result;
  auto thunk = PcThunks_.find(targetVA);
  if (thunk != PcThunks_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::PcThunk;
    result.Name = thunk->second;
    return result;
  }
  auto plt = ExternalPltStubs_.find(targetVA);
  if (plt != ExternalPltStubs_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::ExternalFunction;
    result.Name = plt->second;
    return result;
  }
  auto internal = InternalFunctions_.find(targetVA);
  if (internal != InternalFunctions_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::InternalFunction;
    result.Name = internal->second.Name;
    return result;
  }
  return result;
}

ResolvedCallTarget
NativeAddressResolver::resolveTailBranch(uint64_t targetVA) const {
  ResolvedCallTarget result;
  auto plt = ExternalPltStubs_.find(targetVA);
  if (plt != ExternalPltStubs_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::ExternalFunction;
    result.Name = plt->second;
    return result;
  }
  auto internal = InternalFunctions_.find(targetVA);
  if (internal != InternalFunctions_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::InternalFunction;
    result.Name = internal->second.Name;
    return result;
  }
  return result;
}

ResolvedIndirectSlot
NativeAddressResolver::resolveIndirectSlot(uint64_t slotVA) const {
  ResolvedIndirectSlot result;
  auto external = IndirectExternalFunctionSlots_.find(slotVA);
  if (external != IndirectExternalFunctionSlots_.end()) {
    result.SlotKind = ResolvedIndirectSlot::Kind::ExternalFunction;
    result.Name = external->second;
    return result;
  }
  auto relocated = RelocatedInternalFunctionSlots_.find(slotVA);
  if (relocated != RelocatedInternalFunctionSlots_.end()) {
    result.SlotKind = relocated->second.IsRelroImmutable
                          ? ResolvedIndirectSlot::Kind::RelroInternalFunction
                          : ResolvedIndirectSlot::Kind::MutableRelocatedSlot;
    result.Name = relocated->second.Name;
    return result;
  }
  return result;
}

ResolvedConstant NativeAddressResolver::resolveConstant(
    uint64_t value, uint32_t byteSize, ConstantAddressOrigin origin) const {
  ResolvedConstant result;

  // Only pointer-width constants can denote an address. The caller
  // guarantees byteSize matches the binary pointer size.
  if (byteSize != 4 && byteSize != 8) {
    return result;
  }

  // Defence 1: a raw immediate in a PIE/shared object without text
  // relocations is an ordinary scalar (e.g. movl $0x2000, %edx for
  // BUFSIZ), never a symbolized address.
  if (origin == ConstantAddressOrigin::RawImmediate &&
      BinaryKind_ == NativeBinaryKind::PieOrShared &&
      !HasTextRelocations_) {
    return result;
  }

  // Defence 2: PC thunks and runtime glue are never symbolized as
  // ordinary application functions/data.
  if (PcThunks_.find(value) != PcThunks_.end()) {
    return result;
  }

  // PLT stubs are LinkTrampoline entities, not RuntimeGlue, even
  // though they live in .plt* sections. Check them before the
  // runtime-glue truncation below so `lea foo@PLT(%rip)` can still
  // resolve to an external FunctionRef.
  auto plt = ExternalPltStubs_.find(value);
  if (plt != ExternalPltStubs_.end() &&
      (origin == ConstantAddressOrigin::PcRelativeLea ||
       origin == ConstantAddressOrigin::PicBaseOffset ||
       (BinaryKind_ == NativeBinaryKind::Executable &&
         origin == ConstantAddressOrigin::RawImmediate))) {
    result.RefKind = ResolvedConstant::Kind::FunctionRef;
    result.Name = plt->second;
    result.Offset = 0;
    result.IsExternal = true;
    return result;
  }

  if (isRuntimeGlueAddress(value)) {
    return result;
  }

  auto internal = InternalFunctions_.find(value);
  if (internal != InternalFunctions_.end()) {
    if (internal->second.IsRuntimeGlue) {
      return result;
    }
    result.RefKind = ResolvedConstant::Kind::FunctionRef;
    result.Name = internal->second.Name;
    result.Offset = 0;
    result.IsExternal = false;
    return result;
  }

  auto copySlot = CopyExternalDataSlots_.find(value);
  if (copySlot != CopyExternalDataSlots_.end() &&
      (origin == ConstantAddressOrigin::PcRelativeLea ||
       origin == ConstantAddressOrigin::PicBaseOffset ||
       origin == ConstantAddressOrigin::DirectMemoryAddr)) {
    result.RefKind = ResolvedConstant::Kind::GlobalDataRef;
    result.Name = copySlot->second;
    result.Offset = 0;
    result.IsExternal = true;
    return result;
  }

  return result;
}

ResolvedMemorySlot NativeAddressResolver::resolveStaticMemory(
    uint64_t slotVA, uint32_t size, bool isWrite) const {
  (void)size;
  ResolvedMemorySlot result;

  auto copySlot = CopyExternalDataSlots_.find(slotVA);
  if (copySlot != CopyExternalDataSlots_.end()) {
    result.SlotKind = ResolvedMemorySlot::Kind::CopyExternalData;
    result.Name = copySlot->second;
    result.IsRelroImmutable = false;
    return result;
  }

  // A GOT slot holding &external_data only denotes the external object
  // on reads; a write to the slot itself is ordinary memory.
  auto gotData = GotExternalDataSlots_.find(slotVA);
  if (gotData != GotExternalDataSlots_.end() && !isWrite) {
    result.SlotKind = ResolvedMemorySlot::Kind::GotExternalData;
    result.Name = gotData->second;
    result.IsRelroImmutable = false;
    return result;
  }

  auto externalFn = IndirectExternalFunctionSlots_.find(slotVA);
  if (externalFn != IndirectExternalFunctionSlots_.end()) {
    result.SlotKind = ResolvedMemorySlot::Kind::GotExternalFunction;
    result.Name = externalFn->second;
    auto relocated = RelocatedInternalFunctionSlots_.find(slotVA);
    result.IsRelroImmutable =
        relocated != RelocatedInternalFunctionSlots_.end() &&
        relocated->second.IsRelroImmutable;
    return result;
  }

  auto relocated = RelocatedInternalFunctionSlots_.find(slotVA);
  if (relocated != RelocatedInternalFunctionSlots_.end()) {
    result.SlotKind = relocated->second.IsRelroImmutable
                          ? ResolvedMemorySlot::Kind::RelroPointerSlot
                          : ResolvedMemorySlot::Kind::MutableRelocatedSlot;
    result.Name = relocated->second.Name;
    result.IsRelroImmutable = relocated->second.IsRelroImmutable;
    return result;
  }

  return result;
}

} // namespace notdec::bin2llvm
