# Plan: Indirect Call Signature Canonicalization & `.rodata` Jump-Table Sizing (`scripts/sem_equiv/canonicalize.py`)

## Background & Diagnosis
Triage of Wave 3 (`runs/20261213-wave3-clang22-all107-sem-equiv`, 631 NEQ) identified two high-leverage, 100% sound canonicalization gaps in `scripts/sem_equiv/canonicalize.py`:

1. **Indirect calls (`call ... %fp(...)`) are not canonicalized (~26+ NEQ cases)**:
   - Representative cases:
     - `O2/tail :: xstrtod` (`FUN_b6d0`, 10x across O0/O2/O3/Os): lifted calls `double %1(i64 %RDI.arg, i64 %notdec_stack.native.int108)`, while GT calls `double %fn(ptr, ptr)`.
     - `O2/expr :: mpz_clear` (`FUN_6770`, 6x across O2/O3/Os): lifted calls `tail call void %3(i64 %unique_df00_8, i64 %2)`, while GT calls `tail call void %fn(ptr, i64)`.
     - `O0/dir :: dirfirst_check` (`FUN_c160`, 6x across O0/Os): lifted calls `i64 %6(i64 %a, i64 %b)` followed by `trunc i64 to i32`, while GT calls `i32 %fn(ptr, ptr)`.
     - `O0/du :: call_addfn` (`FUN_7210`, 4x across O0/O2/O3/Os): lifted calls `i64 %0(i64 %RDI.arg, i64 %RSI.arg, i64 %RDX.arg.wide)`, while GT calls `i32 %fn(ptr, ptr, i32)`.
   - Root cause: `canonicalize.py` line 1701 (`cm = re.search(r'@(...)\s*\(', rest)`) skips any indirect call (`%fp(...)`) and falls back to `self.generic_line(...)`. Alive2 therefore sees `call double %fp(i64, i64)` in target vs `call double %fp(ptr, ptr)` in source (or `i64` vs `i32` return/arg width), producing `target_more_undefined`.

2. **`.rodata` jump-table / indexed table loads fail due to truncated synthetic `.rodata` slice (`c_ispunct` 5x + similar jump-table functions)**:
   - Representative case: `O0/chown :: c_ispunct` (`FUN_e110`, 5x).
   - Lifted IR computes `%idx = shl nuw nsw i64 %unique_6b00_8, 2`, `%addr = add nuw nsw i64 %idx, 68344`, `%ptr = inttoptr i64 %addr to ptr`, `load i32, ptr %ptr`, followed by `switch i32 %val, label %native_indirect_default_e128 [...]`.
   - Root cause: check how `canonicalize.py` (`_synthetic_rodata` / `symbolize_rodata` / `_replace_typed_literals`) handles address `68344` (`0x10af8`) in `O0/chown`: either `_synthetic_rodata` truncates the global at a NUL byte or small cap (so `idx * 4` goes out-of-bounds of the synthetic global and Alive2 flags UB), OR `add nuw nsw i64 %unique_4900_8, 68344` was already replaced with `ptrtoint` or not properly sized to cover the jump table / section slice up to the next symbol/end of `.rodata`.

## Requirements & Soundness Invariants
1. **Indirect call canonicalization (100% sound ABI type-matching)**:
   - Parse indirect calls in GT IR (`src.ll`) to collect the list of GT indirect call signatures `(ret_type, [arg_types], is_vararg)` present in the GT function.
   - When rewriting a lifted indirect call `(tail )?call <ret> %fp(<args>)`:
     - Match it to a GT indirect call signature ONLY when unambiguous:
       - All GT indirect calls in the function share the same signature, OR the lifted indirect call matches a unique GT indirect call signature with the same argument count (arity) and compatible SysV ABI types (`i64` <-> `ptr`, wider `iN` <-> narrower `iM` integer, identical FP types).
       - Never fabricate missing arguments or drop live arguments. If arity differs or multiple distinct GT indirect signatures of the same arity exist and cannot be uniquely matched by type compatibility, leave the indirect call untouched.
     - Adapt each lifted argument to the matched GT parameter type using the existing `_transform_arg` machinery (`inttoptr` for `i64 -> ptr`, `trunc`/`zext`/`sext` for integer width adaptation, preserving `addr_int_ssas` / `ptrtoint` elimination where applicable).
     - Adapt the indirect call's return type to the matched GT return type using the exact same return-adaptation logic as direct calls (`ptr -> i64` via `ptrtoint`, `i32 -> i64` via `zext`/`sext`, etc.).
     - Preserve `tail` / calling convention / `fastcc` if present, and strip metadata/attr groups cleanly.
2. **`.rodata` jump-table / indexed table symbolization (100% sound)**:
   - Inspect why `O0/chown :: c_ispunct` (`FUN_e110`) currently fails Alive2 (`canonicalize.py` output `src.ll` / `tgt.ll`).
   - Fix `_synthetic_rodata` and/or `symbolize_rodata` so that `.rodata` tables referenced via `add %idx, BASE` (especially 32-bit/64-bit jump tables containing zero bytes!) are materialized with sufficient length from the binary's actual `.rodata` bytes (e.g. up to the next known `.rodata` symbol or a generous safe cap such as 4096 bytes / end of `.rodata` section, without stopping at embedded `\x00` bytes when used for non-string indexed table loads, or bounding cleanly by `.rodata` section end + next symbol boundary).
   - Verify that `src.ll` and `tgt.ll` pass `opt -passes=verify` and Alive2 proves `EQ` on `O0/chown :: c_ispunct` without introducing unsoundness or regressions on existing `.rodata` string tests.
3. **Tests & Verification**:
   - Add targeted unit tests in `tests/sem_equiv/` (or existing test suite under `scripts/sem_equiv` / `tests/`) covering:
     - Indirect call canonicalization (arg `i64 -> ptr`, arg `i64 -> i32`, return `i32 -> i64`, `tail call void %fp(ptr, i64)`, and negative test: ambiguous/mismatched-arity indirect calls left untouched).
     - `.rodata` jump-table symbolization with embedded zero bytes (e.g. negative `i32` offsets).
   - Run existing `sem_equiv` test suite (all tests must pass).
   - Run `scripts/native-sem-equiv-verify.py` directly on the representative coreutils cases:
     - `O2/tail` (`xstrtod`)
     - `O2/expr` (`mpz_clear`)
     - `O0/dir` (`dirfirst_check`)
     - `O0/du` (`call_addfn`)
     - `O0/chown` (`c_ispunct`)
     Confirm each target function transitions from `NEQ` to `EQ` (and no regressions in those binaries).

## Scope
- Only touch `scripts/sem_equiv/canonicalize.py` and its unit tests (plus this plan file if noting results).
- Do NOT touch C++ files, `Prompts.md`, or `/sn640/NotDec-bin2llvm-Bench`.
- Do NOT commit; leave changes unstaged/staged for Reviewer audit.

## Implementation results (2026-12-13, uncommitted for Reviewer audit)

Diagnosis confirmed on the actual Wave 3 canonicalized pairs
(`gt_canonical.ll`/`lifted_canonical.ll` regenerated per function):
lifted indirect calls carried register-width `i64` args/results vs
GT `ptr`/`i32` signatures, and `c_ispunct`'s synthetic jump-table
global was truncated at the old 64-byte cap (table is 376 bytes to
end of `.rodata`).

Changes, all in `scripts/sem_equiv/canonicalize.py`:

1. **Indirect calls** (`CanonContext._gt_indirect_signatures`,
   `_match_gt_indirect_sig`, `transform_indirect_call_line`, routed
   in `build()` at level A only): GT indirect signatures are parsed
   from the GT pair function; a lifted indirect call is rewritten
   only on a *unique* ABI-compatible match (exact arity -- never
   fabricate/drop args; distinct-signature ambiguity, float/type
   mismatch, aggregate types, cc conflicts, and live results under
   a GT `void` return all leave the call untouched).  Args adapt via
   the existing `_transform_arg` (`inttoptr`, `trunc`/`zext`/`sext`,
   GT `signext` honored); returns adapt exactly like direct calls
   (fresh result + `zext`/`ptrtoint` back to the lifted type; void
   drop only when the result is dead, wrapper-discarded (only use
   is the lifted `ret` under a GT-`void` function), or noreturn).
   `tail` and `fastcc`/`tailcc`/`coldcc` are preserved.
2. **`.rodata` sizing** (`_synthetic_rodata` /
   `_synthetic_rodata_bound` / `resolve_address(indexed=...)`):
   synthetic globals now span to the next `.rodata` object or
   section end (cap 4096), instead of 64 bytes; indexed bases
   (`add %idx, BASE` in `symbolize_rodata` and address binops in
   `generic_line`) never stop at embedded NULs, and a short string
   synthetic is extended in place on a later indexed reference.
   Short printable strings keep their NUL-terminated length;
   all bytes come verbatim from the binary section.
3. **Indexed-load folding** (`symbolize_rodata`): Alive2 drops
   constant initializers over ~128-256 bytes ("Large constant
   initializer removed" -> failed-to-prove), so a correctly sized
   376-byte table still cannot prove.  Plain integer loads
   (align <= 1) from synthetic tables > 128 bytes whose index
   derives from a constant `shl` are folded to an
   `icmp eq`/`select` chain over the verbatim table entries; the
   synthetic global and its now-dead GEP are then dropped.
4. **Pointer-provenance store lift** (`apply_ptr_lift`): necessary
   for `dirfirst_check` beyond the signature fix -- the callee/args
   round-trip through spill slots stored as `i64 ptrtoint`, and
   Alive2 loses block identity on the integer round-trip
   (minimal-pair verified).  When every store to a lifted-load slot
   is a direct `ptrtoint(ptr %src)` and the slot never escapes,
   stores are rewritten to `store ptr %src`; any other store or
   escaping use disqualifies the slot.

Tests: new `tests/sem_equiv_canonicalize_test.py` (registered in
CMakeLists as `notdec.sem_equiv_canonicalize.unit`) covering
i64->ptr / i64->i32 args, i32->i64 and ptr->i64 returns, tail-void,
ambiguous/arity-mismatch/float-mismatch negatives, the void-drop
guard, level-A gating, build routing, store-lift positives and
negatives, jump-table sizing with embedded zeros/negative offsets,
string preservation, and load folding (incl. small-table and
GEP-with-other-uses negatives).  The two pre-existing Python test
files in `tests/` also pass.

Verification (all five targets now **EQ**, `proved_correct`):
single-function runs through the full per-function pipeline
(demanded-ret + dead-param maps, `canonicalize_one_pair`, Alive2
cascade) and full `scripts/native-sem-equiv-verify.py` runs
(--workers 16) on each binary.  Full-run counts vs Wave 3:
O2/tail EQ 28->29 NEQ 3->2 (`xstrtod` EQ); O2/expr EQ 19->20
NEQ 5->4 (`mpz_clear` EQ); O0/dir EQ 167->172 NEQ 20->18
(`dirfirst_check` EQ); O0/du EQ 84->88 NEQ 8->6 (`call_addfn` EQ);
O0/chown EQ 104->106 NEQ 7->5 (`c_ispunct` EQ).  No EQ->NEQ
regressions in any binary (only EQ->TIMEOUT SMT-budget flips);
the two `human_readable` ERRORs are pre-existing in Wave 3.
