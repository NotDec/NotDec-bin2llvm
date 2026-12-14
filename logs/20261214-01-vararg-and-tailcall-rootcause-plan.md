# Plan: Root-Cause Fixes for Vararg Semantics & Tail-Jump Boundary Divergence (Clang 22 Coreutils)

> **Supersedes**: `worktrees/NotDec-bin2llvm3/logs/20261213-09-arch-vararg-and-tailcall-semantics.md` (which misattributed `proper_name_lite` to disabled `InterfacePruning.cpp`, overlooked `NativeVarArgRewrite` missing Clang 22 vararg prologues, overlooked `RegisterExternalShapes` ignoring `ExplicitCopy` and skipping integer varargs when `al != 0`, and framed Cluster 2 Option A/B as mutually exclusive).

## Background & Root-Cause Summary

From Wave 4 (`runs/20261213-wave4-clang22-all107-sem-equiv`, `567 NEQ` remaining on 428 Clang 22 coreutils cases), ~320+ NEQs stem from four concrete, independent root causes across four disjoint file sets:

1. **T1 (`fix-vararg-clang22-prologue`) — Internal Vararg Prologue Recovery & Stack Overflow Demand (`dup_safer` 42x, `proper_name_lite` 30x, `parse_user_spec` 4x, `file_type` 3x)**:
   - **Root cause**: `NativeVarArgRewrite` (`EnableVarArgRecovery=true`) emits **0** `llvm.va_start` rewrites on `O2/chcon` (`rpl_fcntl`, `FUN_98c0`) and `O2/hostid` (`parse_gnu_standard_options_only`, `FUN_2890`).
     - `rpl_fcntl` (`0x98c0`): 2 fixed GP args (`rdi, rsi`), spills `rdx..r9` to `0x30..0x48(%rsp)` + `test %al,%al; je; movaps %xmm0..%xmm7, 0x50..0xc0(%rsp)`. Failure leaves `FUN_98c0` as a non-vararg 7-arg function `(RDI..R9, i8 RAX)`, forcing `dup_safer` (`FUN_9e00`) to over-capture dead `%RCX/%R8/%R9`.
     - `parse_gnu_standard_options_only` (`0x2890`): 6 fixed GP args (`rdi..r9`) + 1 fixed stack arg (`stack+8`), spills **0 GP regs** and only `xmm0..xmm7` under `test %al,%al`. Failure leaves `FUN_2890` non-vararg without modeling `overflow_arg_area` (`stack+16`, `stack+24`), so `NativeRegisterDemandAnalysis` treats `main`'s `push %r10` (return value of `proper_name_lite`) as a dead local frame store and drops `proper_name_lite`'s `RAX` return to `void`.
   - **Fix**:
     - Diagnose why `NativeVarArgRewrite::analyzeFunction` / `validateSaveAreaCandidate` (`lib/passes/vararg/NativeVarArgRewrite.cpp:850-1095`) rejects Clang 22's vararg prologues (both GP+XMM and 0-GP / XMM-only prologues, plus `va_list` init field patterns) and extend it cleanly.
     - Ensure callers of internal vararg functions (`isNativeVarArgFunction` / `callee->isVarArg()`) register outgoing stack-slot / GP-reg vararg demand in `NativeRegisterDemandAnalysis` (or via `inferExternalCallShapes` / `InternalVarArg` callsite evidence) so `proper_name_lite`'s return value pushed to `stack+16` is demanded and `proper_name_lite` keeps its `i64` return type.

2. **T2 (`fix-ext-vararg-callsite-evidence`) — Known-Vararg External Callsite Evidence (`gmp_die` 6x, `gmp_default_*` 16x, `xdectoumax`/`xdectoimax` 26x, `xstrtol_fatal` 24x, `rpl_fcntl_DUPFD` 37x, `opendirat` 30x, `diropen` 23x, `od print_*` 24x)**:
   - **Root cause**:
     - In `RegisterExternalShapes.cpp:917-973` (known vararg callsite inference):
       1. Lines 919–942: when `sseVarArgs != 0` (`%al != 0`), it adds `floatSlots` and executes `continue;`, **completely skipping all integer varargs** at the same callsite!
       2. Lines 951–973: it only accepts `evidence.Origin == LocalDefinition`, ignoring `evidence.ExplicitCopy` (`mov %rdi, %rcx` in `O2/expr::gmp_die`, callee-saved register copies in `xnumtoumax`/`xstrtol_fatal`) and `ForwardedEntry` + `CallerInput`, even though `RegisterSummaryFlow.cpp:185-191, 401-408` already computes `ExplicitCopy` / `ForwardedEntryLike` / `CallerInput` and `localDefinitionPrefix` (`RegisterExternalShapes.cpp:440-495`) already uses them!
       3. In `O0/b2sum::rpl_fcntl_DUPFD` (`0xee60`: `mov %esi, -0x8(%rbp); mov -0x8(%rbp), %edx; call fcntl`), lifted IR calls `fcntl(zext(%RDI), 0, i64 0)` instead of `zext(%RSI)` — trace how narrow 32-bit entry copy through local frame slot loses `%RSI` origin/value in `RegisterSummaryFlow` / `NativeLocalRegisterSSA` / `RegisterExternalShapes` and fix it soundly.
   - **Fix**:
     - Do NOT add brittle `.rodata` format-string or POSIX `cmd`/`flags` special-case parsers in this ticket.
     - Fix the general ABI dataflow rules in `RegisterExternalShapes.cpp` (and `RegisterSummaryFlow.cpp` if needed for narrow entry-copy tracking):
       1. Allow both `floatSlots` (when `sseVarArgs != 0`) AND `integerSlots` tail inputs at the same known-vararg callsite (remove the early `continue`).
       2. Accept `ExplicitCopy` (explicit `mov` from entry/callee-saved register into a vararg slot) and sound `ForwardedEntry` + `CallerInput` prefixes in known-vararg integer/float tails, respecting `MaxArgs` and avoiding spurious `gap_read`s.
       3. Fix `O0` `rpl_fcntl_DUPFD`'s dropped `%ESI -> %EDX` vararg value so `fcntl` receives `zext(%RSI.arg)` instead of `i64 0`.

3. **T3 (`fix-sem-equiv-gt-tail-inline`) — Verifier Bounded Same-Module GT Inlining (Cluster 2 Option B: `quotearg_style` 19x, `filemodestring` 12x, `x2realloc` 2x, `xinmalloc` 2x, `format_address_label` 1x, `out_string`/`out_uint` 2x)**:
   - **Root cause**: When a stripped binary merges a single-predecessor tail-jump target into its caller, lifted IR is 100% semantically equivalent to the binary, but per-function Alive2 compares the inlined `tgt.ll` body against `src.ll` calling an opaque external declaration `@target_fn`.
   - **Fix**:
     - In `scripts/sem_equiv/canonicalize.py` (and `verify_alive2.py` if threading GT module bitcode/IR is needed): when `src.ll` has a direct call (especially `tail call` / single-call wrapper) to an intra-module GT function `@callee` that is **not** called by `tgt.ll`, and `@callee` has a small definition in the case's GT bitcode (`bc_paths`, e.g., depth 1, bounded instruction count `<= 150`, non-recursive, non-vararg), inline `@callee` into `src.ll` (using LLVM `opt -passes=always-inline` with `alwaysinline` attribute or clean IR inlining) before Alive2 verification.
     - **Soundness invariant**: Only inline GT's own verified bitcode definition of `@callee` from the same binary's `bc_paths`; never fabricate or alter semantics. Add positive and negative unit tests in `tests/sem_equiv_canonicalize_test.py`.

4. **T4 (`fix-discovery-ehframe-tail-split`) — `.eh_frame` FDE Boundary Splitting for GTIRB Tail-Jumps (Cluster 2 Option A: `quotearg_style`, `filemodestring`)**:
   - **Root cause**: `PcodeLowererCfg.cpp:953-962` already preserves cross-function `jmp` targets as `tail call` whenever the target is not in `BlockForAddress`. However, `GtirbFunctionFactsAnalyzer` (`lib/discovery/NativeGtirbFacts.cpp:154-270`) imports `ddisasm` merged functions verbatim without splitting blocks that belong to a separate `.eh_frame` FDE (`0x491e..0x495f` in `Os/cat`, `0xf600..0xf773` in `O2/dir`).
   - **Fix**:
     - In `lib/discovery/NativeGtirbFacts.cpp` (or a post-GTIRB pass in `lib/discovery/NativeAnalysis.cpp` where `.eh_frame` FDEs from `NativeEhFrame.cpp` are available): when a GTIRB function contains basic blocks whose address range matches a distinct `.eh_frame` FDE `[fdeStart, fdeEnd)` with `fdeStart != function.Entry` (and `fdeStart` is a block start), split those blocks out into their own `NativeFunction` at `fdeStart` (so `PcodeLowererCfg.cpp` automatically lowers the cross-FDE `jmp` as `lowerKnownVoidTailJump`).
     - **Safety invariant**: Only split when the target FDE is a clean, distinct FDE in `.eh_frame` (not a cold split / EH landing pad fragment whose entry is not a standalone FDE start, and preserving all blocks without dropping code). Add unit tests in `tests/native_analysis_facts_test.cpp`.

---

## Ticket Decomposition & Parallel Worktree Plan

All 4 tickets modify **disjoint file sets** and will be allocated separate worktrees via `scripts/get-worktree.sh`:

| Ticket | Branch | Allowed Files | Primary Unit Test Targets | Representative Wave 4 Cases |
|---|---|---|---|---|
| **T1** | `fix-vararg-clang22-prologue` | `lib/passes/vararg/NativeVarArgRewrite.cpp`, `lib/passes/register/NativeRegisterDemandAnalysis.cpp` (if needed), `tests/native_register_vararg_test.cpp`, `tests/native_register_demand_test.cpp` | `native_register_vararg_test`, `native_register_demand_test`, `native_register_interface_test` | `O2/chcon` (`dup_safer`, `rpl_fcntl`), `O2/hostid` (`proper_name_lite`, `FUN_2890`) |
| **T2** | `fix-ext-vararg-callsite-evidence` | `lib/passes/register/RegisterExternalShapes.cpp`, `lib/passes/register/RegisterSummaryFlow.cpp` (if needed), `tests/native_register_summary_test.cpp`, `tests/native_register_vararg_test.cpp` (only if T1 merged first; otherwise `native_register_summary_test.cpp`) | `native_register_summary_test`, `native_register_localssa_test`, `native_register_interface_test` | `O2/expr` (`gmp_die`), `O0/b2sum` (`rpl_fcntl_DUPFD`), `O2/b2sum` (`xdectoumax`) |
| **T3** | `fix-sem-equiv-gt-tail-inline` | `scripts/sem_equiv/canonicalize.py`, `scripts/sem_equiv/verify_alive2.py` (if needed), `tests/sem_equiv_canonicalize_test.py` | `python3 tests/sem_equiv_canonicalize_test.py` | `Os/cat` (`quotearg_style`), `O2/dir` (`filemodestring`), `Os/fold` (`x2realloc`) |
| **T4** | `fix-discovery-ehframe-tail-split` | `lib/discovery/NativeGtirbFacts.cpp`, `lib/discovery/NativeAnalysis.cpp`, `tests/native_analysis_facts_test.cpp` | `native_analysis_facts_test` | `Os/cat` (`FUN_499f` calls `FUN_491e`), `O2/dir` (`FUN_f780` calls `FUN_f600`) |

### Execution & Merge Policy (per `workflow/DSH-AGENT.md`)
1. Allocate separate worktrees for T1, T2, T3, T4 via `scripts/get-worktree.sh allocate <branch>`.
2. Dispatch DSH tickets in parallel where safe (T3 is Python-only so zero link contention; T1/T2/T4 build small unit test binaries first, avoiding concurrent `notdec-native-llvm` linking).
3. After each DSH ticket completes (`exit=0` and `final.reason.kind == "completed"`), Reviewer audits `git status -s`, `git diff`, unit tests, and representative binary lifting + Alive2 verification.
4. Rebase each approved branch linearly onto `main`, fast-forward merge, free worktrees, and record outcomes below.
5. Only after T1 + T2 + T3 + T4 are merged and measured on affected Clang 22 cases, decide whether a follow-up ticket is needed for any genuinely ambiguous pure-passthrough vararg callsites.

---

## Execution Log (Updated by Reviewer after Audit)
- [x] T1 (`fix-vararg-clang22-prologue`, `fcafe47`): Merged. `O2/chcon::rpl_fcntl` (`FUN_98c0`) & `O2/hostid::parse_gnu_standard_options_only` (`FUN_2890`) now recovered with `llvm.va_start` + `...`; `O2/chcon::dup_safer` (`FUN_9e00`) lifted cleanly to `i32 @FUN_9e00(i64 %RDI.arg) { call i32 (i64, i64, ...) @FUN_98c0(%RDI.arg, 0, 3) }`.
- [x] T2 (`fix-ext-vararg-callsite-evidence`, `2f74472`): Merged. Fixed `sseVarArgs != 0` skipping integer varargs, added `acceptsVarArgTail`, and fixed narrow frame-copy origin in `RegisterSummaryFlow`.
- [x] T4 (`fix-discovery-ehframe-tail-split`, `16cd179`): Merged. Added `.eh_frame` FDE tail-split logic + unit tests.
- [x] T3 (`fix-sem-equiv-gt-tail-inline`, `be7df8f`): Merged. `sem_equiv_canonicalize_test` 33/33 pass; `Os/cat::quotearg_style` NEQ→EQ; `O2/dir::filemodestring` NEQ→TIMEOUT (uncovering a real C++ `packsswb` missing-store lifting bug in `strmode`).

## Follow-Up Tickets (From Main End-to-End Verification)
End-to-end lifting of 6 representative Clang 22 binaries on `main` (`be7df8f`) succeeded with `lift_rc=0, verify_rc=0` on all 6, and pinpointed 3 remaining gaps across disjoint file sets:

- [x] **T5a (`fix-padslot-vararg-push`, `d81b684`)**: Merged. Added 3-layer defense in `NativeStackPadSlot.cpp` (sandwiched outgoing push guard, live call-return/computed value guard, pre-frame XMM-only vararg prologue detection). `O2/hostid::proper_name_lite` (`FUN_2a50`) now returns `i64`; full `O2/hostid` Alive2: `EQ=11, NEQ=0, ERROR=0, VERIFY_FAIL=0`.
- [x] **T5b (`fix-vararg-test-and-ext-e2e`, `c76610d`)**: Merged. Updated `testKnownVarArgUsesSseCountForFloatTail` (float-only 4-arg + mixed float+int 6-arg) and accepted cross-register entry copies in `NativeRegisterInterfaceRewrite::appendVarArgTails` + `augmentShapesForCrossRegisterEntryVarArgTails`. `O2/expr::gmp_die` (`FUN_2360`) now passes `i64 %RDI.arg` as 4th arg to `@__fprintf_chk`; `O0/b2sum::rpl_fcntl_DUPFD` (`FUN_ee60`) now passes `zext i32 %RSI.arg to i64` as 3rd arg to `@fcntl`.
- [x] **T5c (`fix-gtirb-ehframe-split-e2e`, `c63f361`)** + **T5d (`fix-analysis-facts-test-text-addr`, `43ee8b1`)**: Merged. Added 2nd-phase confirmation in `splitGtirbFunctionsAtEhFrameFdes` (after `importCfgEdges`, checking disjoint `.eh_frame` FDEs + unconditional tail-jump with no local successors) so `FlowFactNormalizer` does not fold `FUN_491e`/`FUN_f600` back into `FUN_499f`/`FUN_f780`. `Os/cat::quotearg_style` calls `@FUN_491e` cleanly (full `Os/cat` Alive2: `matched=36, EQ=20, NEQ=0, ERROR=0, VERIFY_FAIL=0`); `O2/dir::filemodestring` calls `@FUN_f600` cleanly.

## Final Verification on `main` (`43ee8b1`)
- All 8/8 unit test suites pass on GTIRB-enabled `main` build (`native_stack_pad_slot_test`, `native_register_vararg_test`, `native_register_demand_test`, `native_register_summary_test`, `native_register_localssa_test`, `native_register_interface_test`, `native_analysis_facts_test`, `tests/sem_equiv_canonicalize_test.py`).
- All 6/6 representative Clang 22 coreutils binaries lift (`lift_rc=0`) and verify (`opt -passes=verify` `rc=0`) with every target function restored cleanly.
