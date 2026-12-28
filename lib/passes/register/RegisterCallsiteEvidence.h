#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace llvm {
class CallBase;
} // namespace llvm

namespace notdec::bin2llvm {

enum class NativeRegisterCallInputSlotKind {
  Register,
  Stack,
};

struct NativeRegisterCallInputSlot {
  NativeRegisterCallInputSlotKind Kind =
      NativeRegisterCallInputSlotKind::Register;
  std::string UnitName;
  // Stack slots are ABI pentry-derived locations.  StackOffset is the callee
  // entry-SP relative offset from cspec; caller-side matching adjusts it by the
  // cspec stackshift before looking for the store before CALL.
  std::string StackSpace;
  uint64_t StackOffset = 0;
  uint32_t StackSize = 0;
  uint32_t StackAlign = 0;
  unsigned OffsetBits = 0;
  unsigned SizeBits = 0;
  // True for ABI floating-point slots backed by a lifted integer register.
  bool Float = false;
};

struct NativeExternalCallShape {
  std::vector<NativeRegisterCallInputSlot> Inputs;
  // Candidate vararg tail slots inspected during Phase 1 callsite evidence
  // collection.
  std::vector<NativeRegisterCallInputSlot> VarArgInputs;
  unsigned FixedArgs = 0;
  bool VarArg = false;
  bool NoReturn = false;
  unsigned MaxArgs = 0;
  bool FixedInputsComplete = true;
};

using NativeExternalCallShapeMap =
    std::map<std::string, NativeExternalCallShape, std::less<>>;
using NativeExternalCallsiteShapeMap =
    std::map<const llvm::CallBase *, NativeExternalCallShape>;

enum class NativeRegisterCallsiteValueOrigin {
  LocalDefinition,
  ForwardedEntry,
  Mixed,
  CallClobber,
  Unknown,
};

struct NativeRegisterCallsiteSlotEvidence {
  unsigned Index = 0;
  NativeRegisterCallInputSlotKind Kind =
      NativeRegisterCallInputSlotKind::Register;
  std::string UnitName;
  std::string StackSpace;
  uint64_t StackOffset = 0;
  uint32_t StackSize = 0;
  uint32_t StackAlign = 0;
  unsigned OffsetBits = 0;
  unsigned SizeBits = 0;
  bool Float = false;
  // When the last write before the call made this stack slot LocalDefinition
  // with a store wider than the ABI evidence grid (e.g. an i386 fstpl double
  // inside a 4-byte vararg grid), the store's byte width and float-ness.
  uint32_t StoreSizeBytes = 0;
  bool StoreIsFloat = false;
  NativeRegisterCallsiteValueOrigin Origin =
      NativeRegisterCallsiteValueOrigin::Unknown;
  // LocalDefinition 的值在调用点前已经被读过（本块内最后一次写之后、调用点之前
  // 有对同一寄存器的读）：多半只是给别的用途/实参准备的临时值。推断时只在
  // "连续证据的尾部"把它排除。
  bool ConsumedLocal = false;
  // 该槽当前持有的值只由入口值组成（未触碰的 Entry 或整寄存器入口值拷贝），
  // 没有本地计算：即"透传值"。
  bool ForwardedEntryLike = false;
  // 该寄存器是当前函数自己的输入（其入口值在本调用点之前已被真实消费）。
  bool CallerInput = false;
  // 该槽是显式整寄存器拷贝（如 `mov rdi, rsi`）写出来的。
  bool ExplicitCopy = false;
};

enum class NativeRegisterExternalCallsiteKind {
  UnknownExternal,
  KnownVarArg,
  InternalVarArg,
};

struct NativeRegisterExternalCallsite {
  const llvm::CallBase *Call = nullptr;
  NativeRegisterExternalCallsiteKind Kind =
      NativeRegisterExternalCallsiteKind::UnknownExternal;
  std::string CallerName;
  std::string CalleeName;
  bool Indirect = false;
  std::vector<NativeRegisterCallInputSlot> FixedInputs;
  unsigned FixedArgs = 0;
  unsigned MaxArgs = 0;
  bool FixedInputsComplete = true;
  // SysV x86-64 vararg calls pass the SSE register count in %al before CALL.
  // Captured before local SSA erases dead raw @RAX stores.
  std::optional<unsigned> ConstantLowByteRax;
  std::vector<NativeRegisterCallsiteSlotEvidence> Slots;
};

} // namespace notdec::bin2llvm
