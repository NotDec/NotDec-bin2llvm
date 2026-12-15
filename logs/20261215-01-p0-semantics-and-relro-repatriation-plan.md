# Plan: P0 Real-Semantics Fixes & RELRO GOT Repatriation (Post-Wave 6 Strategy Reset)

## User Prompt & Context
> 阅读 `worktrees/messages.md`，基于当前的问题重新思考一下解决方法和策略，思考当前的日志和实现的做法对不对。
> 首先，修改 `workflow/DSH-AGENT.md`，不再加代理，不再使用 `opencodefree / muse-ember-1.1-free`。改成用 `opencode` 的 `deepseek flash`。然后只需要规划，具体的执行交给 `dsh`。参考 `workflow/Reviewer.md`，按照推荐的方式开始做吧。

## Strategy Reset & Audit Findings
1. **Cleaned up stale isolated branches**:
   - Freed `worktrees/NotDec-bin2llvm3` (`arch-vararg-and-tailcall-semantics`, superseded by Waves 5–6) and `worktrees/NotDec-bin2llvm2` (`arch-wave6-residual-semantics`, misclassified local lifting/pass fixes as architectural blocks), and cleared `worktrees/messages.md`.
2. **Hard boundary on `scripts/sem_equiv/canonicalize.py`**:
   - `canonicalize.py` has grown to 7,494 lines; henceforth it must only handle ABI/representation alignment (e.g., SysV slot mapping, bounded same-module GT inlining) and must **not** mask missing C++ lifter semantics. W6-T3's RELRO `.got` (`R_X86_64_GLOB_DAT`) external function pointer folding is repatriated into C++ (`P0-T2`).
3. **Direct IR verification of `print_type_indicator` (3x) and `nstrftime` (4x)**:
   - Inspected Wave 6 `O0/dir::FUN_d8a0` (`print_type_indicator`) and `O0/stat::FUN_9a70` (`nstrftime`): **every caller in the binary genuinely ignores the return value**. Pruning unused internal returns to `void` is whole-program semantically equivalent under `Arch2.md` (`LiveOut ∩ MayBeDefined`), NOT a `NativeRegisterDemandAnalysis` bug. Therefore we do **not** weaken `LiveOut` pruning for these 7 cases.
4. **Wave 6 remaining 135 NEQs breakdown**:
   - `target_more_undefined`: 69, `external_call_ub`: 30, `provenance_inttoptr_external_signature`: 23, `value_mismatch_counterexample`: 13.
   - High-leverage deterministic C++ P0 items selected for parallel execution below (zero file overlap).

---

## Orthogonal P0 Ticket Breakdown (Zero File Overlap)

### P0-T1 (`fix-sse-packss-userops`) — 24 NEQs (`O2/O3/Os` `strmode`)
- **Root cause**: `lib/core/PcodeLowererOps.cpp:1330` (`PcodeLowerer::lowerCallOther`) lowers Sleigh SSE userops `packssdw` (index 131) and `packsswb` (index 130) as opaque `notdec.register.userop.packssdw.i128.i128.i128` / `packsswb` declarations, causing `external_call_ub` across 24 `strmode` cases (e.g. `O2/chmod::FUN_3420`).
- **Fix**:
  - In `lib/core/PcodeLowererOps.cpp` (around `lowerX86Movmskpd` lines 1222–1250 and `lowerCallOther` lines 1330–1366) + `include/notdec-bin2llvm/core/PcodeLowerer.h`:
    - Add semantic lowering for `packssdw` (userop 131) and `packsswb` (userop 130) (and optionally `packuswb`/`packusdw` if cleanly parameterized via a shared helper).
    - Semantics (Intel SDM, little-endian):
      - `packssdw(dst, src)` for vector width `W` bytes (`W` in `{8, 16, 32}`, i.e. 64/128/256-bit): reinterpret `dst` and `src` as `<N x i32>` (`N = W / 4`); saturate each signed `i32` lane to `[-32768, 32767]` (`llvm.smax` / `llvm.smin`) and `trunc` to `<N x i16>`; concatenate `[dst_clamped, src_clamped]` into `<2N x i16>` via `shufflevector` and `bitcast` back to `i(8*W)`.
      - `packsswb(dst, src)` for vector width `W` bytes (`W` in `{8, 16, 32}`): reinterpret `dst` and `src` as `<N x i16>` (`N = W / 2`); saturate each signed `i16` lane to `[-128, 127]` (`llvm.smax` / `llvm.smin`) and `trunc` to `<N x i8>`; concatenate `[dst_clamped, src_clamped]` into `<2N x i8>` via `shufflevector` and `bitcast` back to `i(8*W)`.
    - Note on Sleigh operand layout: verify from `PcodeLowererOps.cpp:1289` (`op.Inputs[0]` is const userop index, `op.Inputs[1]` is `dst`, `op.Inputs[2]` is `src`, `op.Output` is result of matching byte size).
  - Add unit tests in `tests/pcode_to_llvm_test.cpp` covering positive/negative/saturation boundary values for `packssdw` and `packsswb` (64-bit & 128-bit) and verifying no `notdec.register.userop.packss*` is emitted.
- **Allowed files**: `include/notdec-bin2llvm/core/PcodeLowerer.h`, `lib/core/PcodeLowererOps.cpp`, `tests/pcode_to_llvm_test.cpp`.
- **Unit tests**: `pcode_to_llvm_test`.

### P0-T2 (`fix-relro-got-ext-fnptr-in-cpp`) — Repatriate RELRO `.got` External Function Pointer Folding to C++ (46x `O0` `strcmp_*`)
- **Root cause**: In `O0/dir` (and ~46 `O0` `strcmp_*`/`rev_strcmp_*` cases), taking the address of an external function (`mov strcmp@GOTPCREL(%rip), %rdx`) lifts to `%ram_27fa0_8_in = load i64, ptr inttoptr (i64 163744 to ptr), align 1`, where `0x27fa0` is an immutable RELRO `R_X86_64_GLOB_DAT` slot for `@strcmp`. Currently `NativeFunctionPointerPromotion.cpp` only promotes indirect `CallInst`s and skips `target->isDeclaration()`, leaving raw `inttoptr` GOT loads in real `.ll` output (previously masked only in `canonicalize.py` by W6-T3).
- **Fix**:
  - Check whether `NativeLinkedImage` / `NativeRelocationMetadata` already emits `!notdec.relocation.function_pointer` metadata for RELRO `R_X86_64_GLOB_DAT` external function slots (`IsRelroImmutable = true`); if external `GLOB_DAT` slots are missing from `!notdec.relocation.function_pointer`, emit them cleanly from `NativeAddressResolver` / `NativeRelocationMetadata` (using the existing 4-operand metadata schema).
  - In `lib/passes/function-pointer/NativeFunctionPointerPromotion.cpp`:
    - For any slot with `state->IsRelroImmutable && !state->UnknownWrite && state->Targets.size() == 1` (including `target->isDeclaration()`, i.e. external functions in frozen RELRO GOT):
      1. Fold pure pointer-width `LoadInst`s from that exact constant slot address (`!chain.Dynamic && chain.Base == slotAddr` and `load->getType()` matching pointer/pointer-sized integer) directly to `ptrtoint (ptr @target to iW)` (or `@target` if pointer type) so passing `@strcmp` as a callback value is cleanly recovered in lifted IR.
      2. Ensure indirect calls through such slots remain sound (do not break existing non-RELRO or declaration indirect-call typing invariants).
  - Add positive and negative unit tests in `tests/native_linker_test.cpp` (RELRO external `GLOB_DAT` load folds to `ptrtoint @strcmp`; non-RELRO mutable GOT slot does NOT fold; slot with unknown write does NOT fold).
- **Allowed files**: `lib/elf/NativeRelocationMetadata.cpp`, `lib/link/NativeLinkedImage.cpp`, `lib/link/NativeAddressResolver.cpp`, `lib/passes/function-pointer/NativeFunctionPointerPromotion.cpp`, `include/notdec-bin2llvm/passes/function-pointer/NativeFunctionPointerPromotion.h`, `tests/native_linker_test.cpp`.
- **Unit tests**: `native_linker_test`.

### P0-T3 (`fix-os-prologue-push-rax-padslot`) — 13 NEQs (`Os` `xdectoumax` 9x, `Os` `xdectoimax` 4x)
- **Root cause**: In `Os/b2sum::xnumtoumax` (`FUN_795c`), Clang 22 `-Os` emits:
  ```asm
  795c: push %rbp; push %r15; push %r14; push %r13; push %r12; push %rbx
  7966: push %rax          ; 1-byte -Os idiom for `sub $8, %rsp` to allocate `uintmax_t t`
  ...
  7975: mov %rsp, %rcx     ; passes &t as out-param to xstrtoumax (FUN_7a38)
  797a: call 7a38
  ```
  Because `%rsp` escapes to `FUN_7a38` as an output-parameter pointer, `NativeStackPadSlot` does not drop the dead `store` of entry `RAX` emitted by `push %rax`. Consequently, Phase 2 sees an escaped store of entry `RAX` and synthesizes a bogus `i64 %RAX.arg` parameter on `FUN_795c`, causing `FUN_7a15` (`xdectoumax`) to pass 8 arguments with `%R8.arg` duplicated.
- **Fix**:
  - Inspect `lib/passes/stack/NativeStackPadSlot.cpp` where prologue `push %rax` / scratch-register pad-slot stores are analyzed.
  - Safely recognize the SysV x86-64 `-Os` prologue stack-allocation idiom: a prologue `push %rax` (or other non-ABI-input scratch register, specifically `RAX` in non-vararg SysV x86-64 functions) whose stored value is an unmodified entry `RAX` (never written locally before the push), occurring in the entry prologue right after callee-saved pushes before any call/branch, even when the allocated slot's address is later passed to a callee (i.e. `sub $8, %rsp` for a local variable whose address is taken).
  - **Soundness guards (mandatory)**:
    1. Only drop the `store` of the uninitialized entry scratch value (preserving the `RSP -= 8` allocation);
    2. NEVER apply if the function is vararg or has a vararg prologue (`test %al, %al` / `RAX` read as SSE count);
    3. NEVER apply if the pushed register is an ABI integer argument register (`RDI, RSI, RDX, RCX, R8, R9`) or has been locally defined/modified before the push (e.g. `mov`/`call` return value pushed as an outgoing stack argument — preserve T5a's guards!);
    4. NEVER apply if the pushed slot is directly loaded before any write/call that could initialize it (i.e. only safe when the slot is uninitialized local storage whose address is passed to a call or overwritten before local read).
  - Add positive (`Os` `push %rax` prologue + `&slot` passed to call) and negative (vararg `test %al,%al`, ABI arg `push %rdi`, locally-computed `push %rax`, direct read-before-write) unit tests in `tests/native_stack_pad_slot_test.cpp`.
- **Allowed files**: `lib/passes/stack/NativeStackPadSlot.cpp`, `tests/native_stack_pad_slot_test.cpp`.
- **Unit tests**: `native_stack_pad_slot_test`.

---

## Execution Log
- [x] **P0-T1 (`fix-sse-packss-userops`, `30784bf`)**: Merged (linear fast-forward). Implemented signed-saturating packed vector lowering for x86 SSE/MMX `packssdw` (userop 131) & `packsswb` (userop 130) in `lib/core/PcodeLowererOps.cpp` (+88 lines) with 5 new unit tests in `tests/pcode_to_llvm_test.cpp` (+364 lines). Verified `pcode_to_llvm_test` (81/81 pass, exit 0).
- [x] **P0-T3 (`fix-os-prologue-push-rax-padslot`, `f27a0e5`)**: Merged (linear fast-forward). Added sound x86-64 `-Os` prologue `push %rax` dead entry-store removal with an 8-byte must-initialized forward bitmask fixpoint and full vararg/ABI/local-def guards in `lib/passes/stack/NativeStackPadSlot.cpp` (+425 lines) + 6 new unit tests in `tests/native_stack_pad_slot_test.cpp` (+437 lines). Verified `native_stack_pad_slot_test` (pass, exit 0).
- [x] **P0-T2 (`fix-relro-got-ext-fnptr-in-cpp`, `934a2a5`)**: Audited initial DSH output, caught a `thread_local` global-state shortcut, dispatched focused follow-up `P0-T2b` to replace it with explicit `isRelroImmutable` plumbing from `buildNativeAddressResolver` → `NativeAddressResolver::addIndirectExternalFunctionSlot` → `!notdec.relocation.function_pointer` → `NativeFunctionPointerPromotion` (folding pointer-width loads from immutable RELRO GOT slots to `ptrtoint @target` / `@target`, with mismatched-callee guard). Merged (linear fast-forward) with 4 new positive/negative unit tests in `tests/native_linker_test.cpp`. Verified `native_linker_test` (pass, exit 0).

### Next Steps
- Build `notdec-native-llvm` once on `main` (`934a2a5`) and run milestone verification on representative binaries (`O2/chmod::strmode`, `O0/dir::strcmp_name`, `Os/b2sum::xdectoumax`) + affected Wave 6 coreutils slice.
- Next P0/P1 batch: `BSR` zero-input preservation (`randperm_bound`, 3x), audit & retire Phase 3 `augmentShapesForCrossRegisterEntryVarArgTails` after confirming Phase 2 covers all cases, and triage Cluster 4 non-provenance failures (`get_stat_atime_ns`, `base2msbf_encode`, `direct_mode`, `out_string`, `out_uint`).
