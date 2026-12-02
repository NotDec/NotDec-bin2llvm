#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace llvm {
class CallBase;
class Module;
class raw_ostream;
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
  // Known vararg calls read only Inputs during the preliminary summary.
  // Candidate tails are inspected after the bottom-up state has stabilized.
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

enum class NativeRegisterUnknownExternalInputPolicy {
  AbiInputs,
  NoInputs,
};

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
  // Inference widens the vararg slot to this type and covers the following
  // grid slots instead of binding a type-mismatched integer.
  uint32_t StoreSizeBytes = 0;
  bool StoreIsFloat = false;
  NativeRegisterCallsiteValueOrigin Origin =
      NativeRegisterCallsiteValueOrigin::Unknown;
  // LocalDefinition 的值在调用点前已经被读过（本块内最后一次写之后、调用点之前
  // 有对同一寄存器的 load）：它多半只是给别的用途/实参准备的临时值
  // （`lea name,%rcx; mov %rcx,%rdx; call f`、或先 `mov %rcx,-0x90(%rbp)`
  // 再调用）。推断时只在"连续证据的尾部"把它排除，见 localDefinitionPrefix()。
  bool ConsumedLocal = false;
  // 该槽当前持有的值只由入口值组成（未触碰的 Entry 或整寄存器入口值拷贝），
  // 没有本地计算：即"透传值"。用于 localDefinitionPrefix 的前导透传段计数。
  bool ForwardedEntryLike = false;
  // 该寄存器是**当前函数自己的输入**（其入口值在本调用点之前已经被读过，
  // 即 forward 状态的 MayUseEntry 覆盖该槽）。前导透传段里只有这种槽才算
  // "函数自己拥有的、可以免费转发下去的实参"：把函数从未当输入用过的
  // 寄存器转发给 callee 只会凭空造一条入口读。
  bool CallerInput = false;
  // 该槽是显式整寄存器拷贝（`mov rdi, rsi`）写出来的：即使后面跟着别的
  // 未触碰 Entry，也说明调用至少准备到了这个寄存器。
  bool ExplicitCopy = false;
};

enum class NativeRegisterExternalCallsiteKind {
  UnknownExternal,
  KnownVarArg,
  InternalVarArg,
};

// Evidence is tied to the original call instruction and is only valid until
// SummarySSA starts rewriting calls.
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
  std::vector<NativeRegisterCallsiteSlotEvidence> Slots;
};

struct NativeRegisterSummaryOptions {
  bool AttachMetadata = true;
  bool PrintSummary = false;
  // Registers handled by a dedicated pass, such as stack/frame pointers, can be
  // excluded from this summary without changing the abstract domain.
  std::set<std::string> IgnoredRegisters;
  // Prototype lowering stays in SummarySSA.  RegisterSummary only consumes
  // already-mapped register ranges so both passes use one ABI mapping.
  NativeExternalCallShapeMap ExternalCallShapes;
  NativeExternalCallsiteShapeMap ExternalCallsiteShapes;
  NativeRegisterUnknownExternalInputPolicy UnknownExternalInputPolicy =
      NativeRegisterUnknownExternalInputPolicy::AbiInputs;
  // Callsite evidence only needs the stable bottom-up states.  The preliminary
  // external-call pass can skip return-liveness propagation.
  bool RunTopDownLiveness = true;
  bool CollectExternalCallsiteEvidence = false;
  std::vector<NativeRegisterCallInputSlot> ExternalEvidenceSlots;
  // carrier-first：在 活跃性定点前，把每个 internal callee 的
  // Effects.MayBeDefined 全部作为 LiveOut 初始值。任何"调用后还要读"的位段
  // 都先有返回槽/入口形参；后置 interface-pruning 再做类型级裁剪。
  bool InitializeAllWrittenLive = false;
};

// Per-register result for one function. MayBeEntry/MayBeDefined describe the value
// visible at normal exits; MayUseEntry records whether the function entry value
// may have been read before being killed.
// The bool fields are the whole-register projection (mask non-zero); the
// *MaskHex fields carry the exact bit ranges, which is what later passes use
// for parameter/return width decisions.
struct NativeRegisterSummaryRegister {
  std::string Name;
  bool MayUseEntry = false;
  bool MayBeEntry = true;
  bool MayBeDefined = false;
  bool LiveOut = false;
  // Bit-level facts.  Empty masks mean the whole-register boolean is the only
  // known fact (all-zero / all-one as appropriate).
  std::string MayUseEntryMaskHex;
  std::string MayBeEntryMaskHex;
  std::string MayBeDefinedMaskHex;
  // Bit-level masks refine MayUseEntry/LiveOut for wide backing registers.
  // Empty masks mean the old whole-register boolean is the only known fact.
  std::string LiveInMaskHex;
  std::string LiveOutMaskHex;
  // 返回槽里"可能还是入口值"的位（LiveOut ∩ MayBeEntry ∩ MayBeDefined）。出口要
  // 把这些位交回调用者，入口就必须有形参承载它们，否则按位 SSA 只能寄存器读
  // global。见 Arch2.md 第 13 节的"双向位"。
  std::string ReturnEntryMaskHex;
};

// Function-level public summary. The counters are derived from Registers and
// are kept here so tests, logs, and later pipeline wiring do not need to repeat
// the same scans.
struct NativeRegisterSummaryFunction {
  std::string FunctionName;
  bool NoReturn = false;
  uint64_t LoadsSeen = 0;
  uint64_t StoresSeen = 0;
  uint64_t CallsSeen = 0;
  uint64_t MayUseEntryRegisters = 0;
  uint64_t ModifiedRegisters = 0;
  uint64_t PreservedRegisters = 0;
  uint64_t LiveReturns = 0;
  std::vector<NativeRegisterSummaryRegister> Registers;
};

// Per-site attribution for one source in a register's liveness graph.
struct NativeRegisterLivenessOriginSite {
  std::string Kind;       // "local_read", "external_arg", "abi_root"
  std::string SubKind;    // e.g. "dead_write", "stack_store", "reg_copy", "partial_read", "full_load", "external_call", "abi_return"
  std::string BlockName;  // basic block name where the origin occurs
  std::string Detail;     // compact consumer/callee description
  std::string BitMaskHex; // hex mask of bits that actually contributed
  std::string BitRange;   // compact bit range e.g. "[0:64)", "[8:32)", or hex mask
  bool FeedsDeadWriteOnly = false;
};

// Per-source attribution for one register's liveness graph.
struct NativeRegisterLivenessOriginSource {
  std::string FunctionName;
  bool LocalRead = false;
  bool ExternalArg = false;
  bool AbiRoot = false;
  bool DeadWriteOnly = false;
  uint64_t ReachableNodes = 0;
  std::string ContributedMaskHex;
  std::vector<NativeRegisterLivenessOriginSite> Sites;
};

// Liveness-origin diagnostic summary for one register after the liveness fixpoint.
struct NativeRegisterLivenessOriginReport {
  std::string RegisterName;
  uint64_t Nodes = 0;
  uint64_t Edges = 0;
  uint64_t Sinks = 0;
  uint64_t PassThrough = 0;
  uint64_t ReturnEntryEdges = 0;
  bool EntryOnly = false;
  std::vector<NativeRegisterLivenessOriginSource> Sources;
  std::vector<std::string> PassThroughExamples;
  std::vector<std::string> UnexplainedSources;
};

// Module-level summary for the new SCC/fixpoint register analysis chain.
struct NativeRegisterSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t NoReturnFunctions = 0;
  uint64_t LoadsSeen = 0;
  uint64_t StoresSeen = 0;
  uint64_t CallsSeen = 0;
  uint64_t MayUseEntryRegisters = 0;
  uint64_t ModifiedRegisters = 0;
  uint64_t PreservedRegisters = 0;
  uint64_t LiveReturns = 0;
  std::vector<NativeRegisterSummaryFunction> Functions;
  std::vector<NativeRegisterExternalCallsite> ExternalCallsites;
  std::vector<NativeRegisterLivenessOriginReport> LivenessOrigins;
};

NativeRegisterSummary
runNativeRegisterSummary(llvm::Module &module,
                         const NativeRegisterSummaryOptions &options = {});

void printNativeRegisterSummary(const NativeRegisterSummary &summary,
                                llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
