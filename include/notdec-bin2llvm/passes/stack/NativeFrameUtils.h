#pragma once

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <optional>
#include <utility>

namespace llvm {
class AllocaInst;
class CallBase;
class DataLayout;
class Function;
class Value;
} // namespace llvm

namespace notdec::bin2llvm {

class NativeStackAddressAnalysis;

inline constexpr unsigned NativeFrameOffsetMaxDepth = 32;

inline constexpr llvm::StringLiteral NativeFrameKeepIntrinsicName =
    "notdec.register.native_frame.keep";
bool isNativeFrameKeepIntrinsicName(llvm::StringRef name);
bool isNativeFrameKeepCall(const llvm::CallBase &call);

// Native frame alloca name/object classification.  The three recognized
// prefix families are notdec_stack.native, notdec_stack.aligned, and
// notdec_stack.shadow; native is always included.
bool isNativeStackAllocaName(llvm::StringRef name, bool includeAligned = true,
                             bool includeShadow = true);
bool isNativeStackAlloca(const llvm::AllocaInst &alloca,
                         bool includeAligned = true,
                         bool includeShadow = true);

// Overflow-safe half-open byte-range overlap test: returns true iff
// [lhsOffset, lhsOffset + lhsSize) and [rhsOffset, rhsOffset + rhsSize)
// intersect.  Empty ranges never overlap, and the endpoints are computed in
// 128-bit arithmetic so extreme signed offsets cannot trigger signed-overflow
// undefined behavior.
bool nativeByteRangesOverlap(int64_t lhsOffset, uint64_t lhsSize,
                             int64_t rhsOffset, uint64_t rhsSize);

// Phase 1-3 shared callsite stack-argument offset mapping.
// Read the Phase 1 frozen `!notdec.callsite_sp_offset` metadata (relative to
// the notdec_stack.native frame).
std::optional<int64_t> readNativeCallsiteSpOffset(const llvm::CallBase &call);
// Map a callee stack parameter offset onto the caller native frame.  Dynamic
// SP callsites cannot be mapped statically.  Tail calls do not subtract the
// ABI stack shift; non-tail calls subtract it with overflow checks.  The
// callsite metadata wins; otherwise a NativeFrame SP state from `analysis`
// supplies the base offset; otherwise the caller-relative delta is returned.
std::optional<int64_t> resolveNativeCallerFrameStackOffset(
    const llvm::CallBase &call, int64_t stackOffset, int64_t stackShift,
    bool hasDynamicCallsiteSp, const NativeStackAddressAnalysis *analysis);

// Sound, read-only peel of the lossless bit-reassembly tree emitted by the
// pre-InstCombine local register SSA builder when a value is split into bit
// ranges and rebuilt before use:
//   `or (shl (zext (trunc (lshr x, k)) to iW) to iWidth, k),
//       (zext (trunc x to iW0) to iWidth)`
// including nested `or` trees and `and x, mask` leaf forms.  Every leaf must
// describe a disjoint contiguous bit segment of the same width-wide source and
// the union must cover all bits.  Any missing, overlapping, non-contiguous
// (`and` with holes), `ashr`, or mixed-source leaf returns nullptr.
const llvm::Value *peelLosslessBitReassembly(const llvm::Value *value);
llvm::Value *peelLosslessBitReassembly(llvm::Value *value);

// Resolve a constant byte offset relative to a native frame alloca, including
// GEP chains, ptrtoint/inttoptr round-trips, constant add/sub, and lossless
// bit reassembly.
std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveNativeFrameConstantOffset(llvm::Value *value,
                                 const llvm::DataLayout &layout,
                                 bool includeAligned = true,
                                 bool includeShadow = false);
std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveNativeFrameIntegerConstantOffset(llvm::Value *value,
                                        const llvm::DataLayout &layout,
                                        bool includeAligned = true,
                                        bool includeShadow = false);

// Target-alloca constant offset resolution: pointer and integer forms.
bool resolveConstantAllocaOffset(llvm::Value *pointer,
                                 const llvm::AllocaInst *alloca,
                                 int64_t &offset);
bool resolveIntegerFrameOffset(llvm::Value *value,
                               const llvm::AllocaInst *alloca,
                               int64_t &offset);

// Native frame escape classification and safe-low-bound / derived-frame
// collection helpers.
struct NativeFrameEscapeInfo {
  bool Escapes = false;
  bool HasSafeLowBound = false;
  int64_t SafeLowBound = 0;
};

struct NativeFrameEscapeOptions {
  bool AllowICmp = true;
  bool AllowCallsiteSpHelper = true;
};

bool nativeFrameEscapes(llvm::AllocaInst &frame,
                        NativeFrameEscapeOptions options = {});
NativeFrameEscapeInfo computeNativeFrameEscapeInfo(
    llvm::AllocaInst &frame, const llvm::DataLayout &DL);
bool collectDerivedNativeFrameAllocas(
    const llvm::Value *ptr, llvm::SmallVectorImpl<llvm::AllocaInst *> &out);

// Read-only address-space consistency checks shared by stack cleanup paths.
// functionUsesOnlyAddressSpace verifies that every pointer type reachable from
// the function signature/instructions/constants uses `addressSpace` and that
// no AddrSpaceCast exists anywhere in the function.  Over-budget traversals
// conservatively return false.
bool functionUsesOnlyAddressSpace(const llvm::Function &function,
                                  unsigned addressSpace);
// Iterative value-expression check that every pointer/address-space cast in
// the def-use expression stays in `addressSpace`.  Null values and over-budget
// traversals conservatively return false.
bool valueExpressionStaysInAddressSpace(const llvm::Value *value,
                                        unsigned addressSpace);

} // namespace notdec::bin2llvm
