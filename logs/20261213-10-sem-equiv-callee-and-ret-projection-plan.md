# Plan: SysV-Slot Internal Call Binding, GT-Verified Narrowed Callee Params, & `ptr->void` / O0 `alloca` Return Relaxation

## Background & Diagnosis
Triage of Wave 3 (`runs/20261213-wave3-clang22-all107-sem-equiv`) identified 3 high-leverage, 100% sound canonicalization fixes in `scripts/sem_equiv/canonicalize.py`:

1. **Internal callee argument binding by SysV register slot (`qcopy_acl` 12x + similar callers of dead-param internal callees)**:
   - Representative case: `O2/cp :: qcopy_acl` (`FUN_cf40`, 12x across O0/O2/O3/Os in `cp`/`mv`/`install`).
   - In `O2/cp`, `get_permissions` (`FUN_10740`) has GT signature `i32 @get_permissions(ptr %src_name, i32 %src_desc, i32 %mode, ptr %ctx)`, where params 0 and 1 are dead. NotDec lifts `FUN_10740(i32 %RDX.arg, i64 %RCX.arg)` (only 2 params, in SysV slots 2 and 3).
   - Currently `transform_call_line` binds lifted call arguments **positionally** (`idx = 0, 1`) into GT params `0, 1` and pads trailing params `2, 3` with `0`/`null` — putting live args in the wrong slots and breaking `apply_fix2` (which checks `is_zero_value` on the dead positions `0, 1`)!
   - Fix: when `transform_call_line` aligns a direct call to an internal lifted callee `@FUN_X` that has fewer parameters than GT and whose lifted parameter list carries SysV register names (`%RDI.arg`, `%RSI.arg`, `%RDX.arg`, `%RCX.arg`, `%R8.arg`, `%R9.arg`, `%XMM0.arg`.., `%"stack+N.arg"`), reuse the same SysV register-slot mapping logic from commit `316c0ee` to place each lifted call argument into its true GT parameter index, placing `0`/`null` in skipped dead parameter positions! Then `apply_fix2` will cleanly project out the verified-dead parameter positions from both `src.ll` and `tgt.ll`.
   - Soundness invariant: NEVER pad non-dead parameters to fabricate EQ — `apply_fix2` ONLY drops parameters verified dead in GT's own bitcode (`dead_map`). If a skipped parameter is NOT in `dead_map`, Alive2 will still see the `0`/`null` mismatch and reject as `NEQ`.

2. **GT-verified internal-callee narrowed-param width projection (`print_type_indicator` 6x, `O0 filemodestring` 4x)**:
   - Representative cases:
     - `O0/dir :: print_type_indicator` (`FUN_d8a0`, 6x across O0/Os in `dir`/`ls`/`vdir`): lifted calls `FUN_dd60(i8, i16, i32)` (`get_type_indicator`), while GT calls `get_type_indicator(i1, i32, i32)`.
     - `O0/dir :: filemodestring` (`FUN_105a0`, 4x across O0 in `dir`/`ls`/`vdir`/`stat`): lifted calls `FUN_10310(i16, i64)` (`strmode`), while GT calls `strmode(i32, ptr)`.
   - Root cause: NotDec narrowed `mode_t` (`i32`) to `i16` because `get_type_indicator` and `strmode` only read the low 16 bits (`mode & 0xffff` / `0xf000`). At the callsite, `transform_call_line` `zext`s `i16` to `i32` (clearing upper 16 bits), which disagrees with GT's un-masked `i32 %mode` passed to the opaque declaration `@get_type_indicator` / `@strmode`.
   - Fix: extend the GT bitcode pre-analysis (alongside `build_dead_map`) to compute a `demanded_param_widths` map `{callee_name: {param_idx: demanded_bits}}` using `demanded_bits_in_function` (on `mem2reg`-normalized or O0-alloca-traced GT definitions of each internal callee in `bc_paths`).
   - In v2b (alongside `apply_fix2`), when a callee declaration `@foo` is not defined in `gt_text`, is non-vararg, and GT's own definition of `@foo` proves parameter `j` (integer type `iW`) only demands `d < W` bits (`d in {1, 8, 16, 32}`), AND in `tgt.ll` the corresponding argument is narrowed/masked to `<= d` bits (e.g. `zext i16 ... to i32` or `and i32 ..., 65535`), project parameter `j` in BOTH `src.ll` and `tgt.ll` from `iW` to `i{d}` (inserting `trunc iW %arg to i{d}` at callsites and updating `declare ... @foo` in both modules).
   - Soundness invariant: ONLY project when EVERY GT definition of `@foo` in `bc_paths` proves `demanded_bits <= d` (never for external declarations or functions with unknown/un-analyzed definitions).

3. **`ptr -> void` return relaxation + O0 `alloca`-spilled caller demanded-width (`cache_stat_init` 2x, `get_stat_atime_ns` 3x)**:
   - **3a (`cache_stat_init`, `O0/mv` & `O0/rm`)**: `decide_unified(gt_ret, lifted_ret, demanded_width, never_relax)` currently bails out when `W = int_bits(gt_ret)` is `None` (which includes `gt_ret == "ptr"`!), even when `lifted_ret == "void"` and `demanded_width == 0`.
     - Fix: allow `gt_ret == "ptr"` (or any non-void type when `lifted_ret == "void"` and `demanded_width == 0` and `not never_relax`) to return `("void", f"{gt_ret}->void", False)`. Verify `apply_gt_wrapper` handles `gt_ret == "ptr"` -> `unified_ret == "void"` cleanly (`call ptr @gt_name_orig(...)` followed by `ret void`).
   - **3b (`get_stat_atime_ns`, `O0/cp`, `O0/mv`, `O0/install`)**: At `O0`, GT callers store `call i64 @get_stat_atime_ns(...)` into a local `alloca i64`, then load it and truncate to `i32`. Because `compute_demanded_widths` inspects raw un-`mem2reg`'d GT `.bc` text, `demanded_bits_in_function` sees `store i64 %ret, ptr %local` and conservatively reports `64` instead of `32`.
     - Fix: in `demanded_bits_in_function` (or by tracing single-store non-escaping local `alloca` slots, or running `opt -passes=mem2reg` on caller bitcode when `store` of a tracked call result hits a local `alloca`), propagate demanded bits through local `alloca`s!
     - Soundness invariant: if the `alloca` escapes (passed to a call, stored to memory, GEP'd, ptrtoint'd) or has multiple stores / any 64-bit load consumer, conservatively keep full width `64`. Never relax `nstrftime` (where GT caller demands 32 bits and lifted returns `void`) or `proper_name_lite`/`parse_user_spec` (where GT callers pass the return to vararg calls).

## Verification & Tests
- Add targeted unit tests in `tests/sem_equiv_canonicalize_test.py` covering:
  - Internal callee SysV-slot argument binding (leading dead params `RDI`/`RSI` skipped -> `RDX`/`RCX` placed at indices 2, 3 -> `apply_fix2` projects them out).
  - GT-verified narrowed-param width projection (positive test: `i32` param only demanding 16 bits projected to `i16` in both modules; negative test: param demanding 32 bits NOT projected).
  - `decide_unified` + `apply_gt_wrapper` for `ptr -> void` when `demanded_width == 0` (and negative test when `demanded_width > 0`).
  - `demanded_bits_in_function` / `compute_demanded_widths` tracing through non-escaping O0 local `alloca` (`i64` store -> load -> `trunc i64 to i32` => `32`, and negative test when alloca escapes => `64`).
- Run `python3 tests/sem_equiv_canonicalize_test.py` (all tests must pass).
- Verify with `scripts/native-sem-equiv-verify.py` (or targeted single-function + full-binary runs) on Wave 3 inputs:
  - `O2/cp` (`qcopy_acl`) -> `EQ`
  - `O0/dir` (`print_type_indicator`, `filemodestring`) -> `EQ`
  - `O0/mv` (`cache_stat_init`) -> `EQ`
  - `O0/cp` (`get_stat_atime_ns`) -> `EQ`
  - Verify `O2/stat` (`nstrftime`) stays `NEQ` (soundness check: `demanded_width == 32`, lifted `void` -> MUST NOT relax!).

## Scope
- Only touch `scripts/sem_equiv/canonicalize.py` (and `scripts/sem_equiv/verify_alive2.py` / `scripts/native-sem-equiv-verify.py` ONLY if threading `demanded_param_widths` through the caller is needed) and `tests/sem_equiv_canonicalize_test.py`.
- Do NOT touch C++ files, `Prompts.md`, or `/sn640/NotDec-bin2llvm-Bench`.
- Do NOT commit; leave changes for Reviewer audit.
