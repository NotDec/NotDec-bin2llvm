# Plan: Wave 6 Root-Cause Fixes (~130+ of Remaining 227 Wave 5 NEQs + Real SIMD Bug)

## Background
Wave 5 (`20261214-wave5-clang22-all107-sem-equiv`, `git_head = 949d775`) reduced Clang 22 coreutils NEQs from **567 → 227 (-60.0%)**, raised EQ from **11,248 → 12,020 (+772)**, and slashed residual register reads by **-97.7%** (`16,888 → 391`), with `verify_ok = 428/428` and `VERIFY_FAIL = 0`.

Full triage of all remaining 227 NEQs (75 distinct functions) identified 4 high-leverage, clean, local bug clusters across disjoint file sets:

---

## Ticket Breakdown (Zero File Overlap)

### W6-T1 (`fix-phase2-cross-reg-vararg-demand`) — ~50 NEQs (`xstrtol_fatal` 24, `xdectoumax` 18, `xdectoimax` 8)
- **Root cause**: T5b accepted cross-register `Entry` copies (`mov %r9, %rbx; ...; mov %rbx, %rcx; call @error`) ONLY in Phase 3 (`NativeRegisterInterfaceRewrite::valueIsLocalDefinitionForCallSlot`), NOT in Phase 2 (`RegisterSignatureSlots.cpp:1172-1174` `isNativeLocalDefinitionValueImpl`). Consequently, Phase 3 appended `%R9.arg` (in `xnumtoumax` `FUN_8670`) and `%R8.arg` (in `xstrtol_fatal_` `FUN_ced0`) AFTER Phase 2 had already finished — leaving callers (`xdectoumax`, `xdectoimax`, `xstrtol_fatal`) without Phase 2 bidirectional demand propagation so they pass `0` instead of forwarding their own entry register!
- **Fix**:
  - In `lib/passes/register/RegisterSignatureSlots.cpp:1172-1174`, update `isNativeLocalDefinitionValueImpl` to accept cross-register `Entry` boundary nodes (`(info->Kind == NativeRegisterBoundaryKind::CallOut || info->Kind == NativeRegisterBoundaryKind::Entry) && slotGlobal != nullptr && info->Global != slotGlobal`).
  - Verify `NativeRegisterDemandAnalysis.cpp` seeds `call_in` demand for external/internal vararg callsites using `isNativeLocalDefinitionValue` so Phase 2's bidirectional worklist propagates `%R9` / `%R8` back to `xdectoumax` / `xdectoimax` / `xstrtol_fatal` in true ABI parameter order.
- **Allowed files**: `lib/passes/register/RegisterSignatureSlots.cpp`, `lib/passes/register/NativeRegisterDemandAnalysis.cpp`, `tests/native_register_demand_test.cpp`, `tests/native_register_vararg_test.cpp`.
- **Unit tests**: `native_register_demand_test`, `native_register_vararg_test`, `native_register_interface_test`.

### W6-T2 (`fix-vararg-consumed-local-tail`) — ~28 NEQs (`diropen` 28)
- **Root cause**: In `O2/chcon::diropen` (`0x3c30`), `flags` is computed in `%edx` (`or $0x90900, %edx`), then copied into `%esi` (`mov %edx, %esi`), then `jmp open_safer` (`FUN_9b30`, 2 fixed args: `RDI, RSI`). Because `%edx` was written locally, `appendVarArgTails` (`lib/passes/register/NativeRegisterInterfaceRewrite.cpp:3879+`) and `RegisterExternalShapes.cpp:975+` fail to exclude trailing **already-consumed** scratch registers (whereas `localDefinitionPrefix` at `RegisterExternalShapes.cpp:495` already excludes trailing `ConsumedLocal` slots!), causing `diropen` to pass `%1` twice (`open_safer(%RSI, %1, %1)`) instead of 2 arguments!
- **Fix**:
  - In `lib/passes/register/RegisterExternalShapes.cpp` (known vararg tail loop, ~lines 972-1010): exclude trailing `ConsumedLocal` register slots (matching `localDefinitionPrefix` rule: only trim from the tail, never when a subsequent non-consumed vararg follows).
  - In `lib/passes/register/NativeRegisterInterfaceRewrite.cpp` (`appendVarArgTails`, ~lines 3879-4060): for internal/external vararg tails, exclude trailing GP register candidates whose SSA value was already consumed by an earlier fixed-argument `call_in` (or other instruction before the call, i.e., dead scratch copy like `mov %edx, %esi; call @open_safer`) while never dropping genuine duplicate-value varargs where the register was explicitly set for the vararg slot (e.g. `printf("%d %d", x, x)` — distinguish by whether the value was defined in that register and copied to a fixed arg vs copied into the vararg register, OR check `!ConsumedLocal` from summary/SSA!).
- **Allowed files**: `lib/passes/register/RegisterExternalShapes.cpp`, `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`, `tests/native_register_summary_test.cpp`, `tests/native_register_interface_test.cpp`.
- **Unit tests**: `native_register_summary_test`, `native_register_interface_test`, `native_register_vararg_test`.

### W6-T3 (`fix-sem-equiv-got-fnptr-and-narrow`) — ~54 NEQs (`O0` `strcmp_*`/`rev_strcmp_*` ~46, `O3` `gnu_mbswidth` 5, `O0` `print_type_indicator` 3)
- **Root causes**:
  1. `O0/dir::strcmp_name` (and ~46 `O0` `strcmp_*`/`rev_strcmp_*` in `dir`/`ls`/`vdir`): lifted IR loads `@strcmp` from `.got` (`load i64, ptr inttoptr (i64 163744 to ptr)`, where `0x27fa0` is `R_X86_64_GLOB_DAT strcmp@GLIBC_2.2.5` in RELRO `.got`) and passes it as a function pointer to `FUN_c080`. Because `NativeFunctionPointerPromotion` skips `target->isDeclaration()`, `tgt.ll` keeps a raw `load` from `inttoptr(0x27fa0)` instead of `ptrtoint (ptr @strcmp to i64)`.
  2. `O3/df::gnu_mbswidth` (5x): both `gnu_mbswidth` and `mbsnwidth` (`FUN_9e00`) narrowed `int flags` to `i8 %RSI.arg` — check why `canonicalize.py`'s `demanded_param_widths` projection didn't fire on `mbsnwidth` (and `O0/dir::print_type_indicator` 3x).
- **Fix**:
  - In `scripts/sem_equiv/canonicalize.py`:
    1. When `stripped_elf` has a verified RELRO `R_X86_64_GLOB_DAT` (or `R_X86_64_JUMP_SLOT` in read-only GOT) relocation at address `A` pointing to external symbol `@sym`, fold `load i64, ptr inttoptr (i64 A to ptr)` (in `tgt.ll`) to `ptrtoint (ptr @sym to i64)` (declaring `@sym` if needed, strictly read-only RELRO GOT slots only!).
    2. Fix the narrowed-param projection gap on `O3/df::gnu_mbswidth` (5x) and `O0/dir::print_type_indicator` (3x) with positive and negative soundness tests.
- **Allowed files**: `scripts/sem_equiv/canonicalize.py`, `scripts/sem_equiv/verify_alive2.py` (only if needed), `tests/sem_equiv_canonicalize_test.py`.
- **Unit tests**: `python3 tests/sem_equiv_canonicalize_test.py` + targeted Alive2 on Wave 5 `O0/dir::strcmp_name`, `O3/df::gnu_mbswidth`, `O0/dir::print_type_indicator`.

### W6-T4 (`fix-strmode-packsswb-store`) — Real C++ SIMD Lifting Bug (`O2/dir::strmode`)
- **Root cause**: During T3, Alive2 exposed that `O2/dir::strmode` (`0xf600`, `FUN_f600`) computes `packsswb` in lifted IR without ever storing its result to the stack `alloca`, causing subsequent `select`s to read uninitialized stack bytes (`undef` folded to `'r'`).
- **Fix**:
  - Diagnose from `O2/dir` (`0xf600`) disassembly + `--dump-stages` why the `packsswb` store is dropped (check `PcodeLowererOps.cpp` / `NativeStackFrame.cpp` / `NativeSpillReloadForward.cpp` — if the root cause is a local bug, fix it and add a unit test; if it requires an architectural rewrite, report cleanly without hacking).
- **Allowed files**: `lib/core/PcodeLowererOps.cpp`, `lib/passes/stack/NativeStackFrame.cpp`, `lib/passes/stack/NativeSpillReloadForward.cpp`, `tests/pcode_to_llvm_test.cpp`.
- **Unit tests**: `pcode_to_llvm_test`, `native_spill_reload_forward_test`.

---

## Execution Log
- [x] W6-T1 (`fix-phase2-cross-reg-vararg-demand`, `e3152bf`): Merged. `isNativeLocalDefinitionValueImpl` accepts cross-register `Entry`; `O2/b2sum::xdectoumax` (6 params) and `O2/df::xstrtol_fatal` (5 params) restored in true ABI order.
- [x] W6-T2 (`fix-vararg-consumed-local-tail`, `90d8b13`): Merged. Trimmed trailing `ConsumedLocal` / fixed-arg-duplicated scratch GP slots; `O2/chcon::diropen` calls `open_safer` with 2 args cleanly.
- [x] W6-T4 (`fix-strmode-packsswb-store`, `ad787e6`): Merged. Fixed `stackAllocaStoreIsLoaded` byte-range overlap and excluded `notdec.register.userop.*` from `valueIsRegisterSpill`; `O2/dir::strmode` preserves `store i128` of `packsswb`.
- [x] W6-T3 (`fix-sem-equiv-got-fnptr-and-narrow`, `fa2dbfe`): Merged. Folded RELRO `.got` `R_X86_64_GLOB_DAT` external function pointer loads (46x `O0` `strcmp_*`/`rev_strcmp_*` NEQ→EQ) and generalized `apply_fix2_width` to arbitrary `1 <= d < W` (5x `O3` `gnu_mbswidth` NEQ→EQ). Confirmed `print_type_indicator` (3x) is a genuine lifted bool-return drop (not faked).

## Main Verification (`fa2dbfe`)
- All 10/10 unit test suites pass (`native_stack_pad_slot_test`, `native_spill_reload_forward_test`, `native_register_stack_test`, `native_register_vararg_test`, `native_register_demand_test`, `native_register_summary_test`, `native_register_localssa_test`, `native_register_interface_test`, `native_analysis_facts_test`, `tests/sem_equiv_canonicalize_test.py`).
- All 4/4 target binaries (`O2/b2sum`, `O2/df`, `O2/chcon`, `O2/dir`) lift and verify (`opt -passes=verify`) with exit 0.
