# Plan: Next Batch — Repatriation E2E Rerun + BSR/BSF Zero-Input, Phase 3 VarArg Cleanup & .rodata Constant Folding

## User Prompt & Context
> 继续推进吧，重跑和下一批 C++ 修复与回迁。

## Parallel Breakdown (Zero File Overlap)

### 0. `Verify-Repat` (`verify-repat-e2e`, read-only verification)
- Build `notdec-native-llvm` on `main` (`c945037`) and verify:
  - `O0/dir` (`strcmp_name` directly passes Alive2 EQ without any shim after `Repat-T1`; inspect `splitNonEscapingNativeStackSlots` & `recoverPtrToIntChains` impact on `O0/dir` and `O0/chcon::diropen`);
  - `O2/chmod::strmode` & `Os/b2sum::xdectoumax` non-regression;
  - LLVM 22 `opt -passes=verify` & `--register-read-audit` on all lifted binaries.

### 1. `Next-T1` (`fix-bsr-bsf-zero-input`) — 3 NEQs (`O2/O3/Os` `shuf::randperm_bound`)
- **Root cause**: Clang 22 emits `mov $0x7f, %eax; bsr %rsi, %rax` relying on Intel/AMD hardware preserving `%rax` when `%rsi == 0`, whereas Ghidra Sleigh's `BSR` p-code loop overwrites `%rax` with `63` when `%rsi == 0`.
- **Fix**:
  - In `lib/core/PcodeLowererCfg.cpp` (and `lib/core/PcodeToLLVMInternal.h`), recognize x86/x86-64 `BSR` / `BSF` p-code instruction groups (preserving `ZF = (src == 0) ? 1 : 0` and hardware `dst = (src == 0) ? old_dst : bit_index` using `llvm.ctlz` / `llvm.cttz` with `is_zero_poison = true` + `select`; note 32-bit x86-64 register write zeroes high 32 bits ONLY when `src != 0` and preserves full 64-bit `old_dst` when `src == 0`).
  - Add unit tests in `tests/pcode_to_llvm_test.cpp` covering 64-bit & 32-bit `BSR`/`BSF` with zero and non-zero inputs (verifying `old_dst` preservation on zero input and `ZF` semantics).
- **Allowed files**: `lib/core/PcodeToLLVMInternal.h`, `lib/core/PcodeLowererCfg.cpp`, `tests/pcode_to_llvm_test.cpp`.

### 2. `Next-T2` (`cleanup-retire-phase3-cross-reg-vararg`) — Restore Phase 2 / Phase 3 Architectural Boundary
- **Root cause**: `augmentShapesForCrossRegisterEntryVarArgTails()` (`lib/passes/register/NativeRegisterInterfaceRewrite.cpp:1812-1891`) was added in `T5b` (`c76610d`) to mutate `shape.Params` AFTER Phase 2 finished, violating `Arch2.md` §7–8. After `W6-T1` (`e3152bf`) fixed `isNativeLocalDefinitionValueImpl` in Phase 2, this Phase 3 backdoor should be audited: move any remaining legitimate gap cleanly into Phase 2 (`NativeRegisterDemandAnalysis.cpp`) and remove `augmentShapesForCrossRegisterEntryVarArgTails()`.
- **Allowed files**: `lib/passes/register/NativeRegisterDemandAnalysis.cpp`, `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`, `tests/native_register_vararg_test.cpp`, `tests/native_register_interface_test.cpp`.

### 3. `Next-T3` (`feat-rodata-const-load-folding`) — Repatriate Read-Only `.rodata` Static Scalar Constant Folding to C++
- **Root cause**: `PcodeLowererOps.cpp:271` already queries `Config.AddressResolver.resolveStaticMemory(va, size, /*isWrite=*/false)`, but currently only resolves `CopyExternalData` and `GotExternalData`. Static scalar loads from read-only `PT_LOAD` segments (`.rodata`, `.rodata.cst8`, `.rodata.cst16` — e.g. FP constants, scalar masks/magic numbers) remain raw `load iW, ptr inttoptr (i64 VA to ptr)` in lifted IR.
- **Fix**:
  - Extend `NativeAddressResolver` (projected from `NativeLinkedImage` in `lib/discovery/NativeAnalysis.cpp`) to store immutable read-only `PT_LOAD` byte ranges (strictly `!isWritableInLoadSegments`, excluding any relocated slot address), and expose `resolveReadOnlyBytes(uint64_t va, uint32_t size, ...)` (or a `ReadOnlyConstant` kind in `ResolvedMemorySlot` for 1/2/4/8/16-byte little-endian loads fully contained in a non-writable, non-relocated segment).
  - In `lib/core/PcodeLowererOps.cpp` (`read` for `ram` varnodes and `Load` with constant address), fold immutable read-only static scalar loads (1/2/4/8/16 bytes) directly into `llvm::ConstantInt` (preserving existing `CopyExternalData` / `GotExternalData` / RELRO function pointer precedence).
  - Add positive and negative unit tests in `tests/native_linker_test.cpp` (read-only `.rodata` scalar/16-byte load folds to exact little-endian `ConstantInt`; writable `.data` segment does NOT fold; relocated slot does NOT fold; cross-segment / out-of-bounds read does NOT fold).
- **Allowed files**: `include/notdec-bin2llvm/link/NativeAddressResolver.h`, `lib/link/NativeAddressResolver.cpp`, `lib/discovery/NativeAnalysis.cpp`, `lib/core/PcodeLowererOps.cpp`, `tests/native_linker_test.cpp`.

---

## Execution Log
(Updated by Reviewer after each DSH ticket audit & linear fast-forward merge.)
