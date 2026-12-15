# Plan: Repatriating High-Value Passes from `canonicalize.py` to C++ & Fixing External FnPtr Decl Gap

## User Prompt & Context
> `canonicalize.py` 到底有哪些逻辑，是否存在逻辑值得整理到 C++ 代码里面？验证和端到端验证可以让 `dsh` 做一下，挂在后台。
> 对，按照这个推荐的下一步继续做吧。要不把之前提到的几个值得回迁的都做了吧。

## Goals & Architectural Fit (`Arch2.md`)
All three tickets fit cleanly into existing `Arch2.md` stages (no new pipeline stages) with **zero file overlap**:

1. **Repat-T1 (`fix-canon-ext-fnptr-decl`)**:
   - Fix `scripts/sem_equiv/canonicalize.py` (`CanonContext`) failing to emit `declare` for external function symbols referenced directly in non-callee positions (e.g., `i64 ptrtoint (ptr @strcmp to i64)` emitted natively by C++ after `P0-T2` `934a2a5`), which caused `O0/dir::strcmp_name` to fail base verification with `use of undefined value '@strcmp'`.
   - Keep `fold_relro_got_function_loads` backwards-compatible for older lifted `.ll` inputs (noting C++ now folds RELRO GOT loads natively), and add unit tests in `tests/sem_equiv_canonicalize_test.py`.
   - **Allowed files**: `scripts/sem_equiv/canonicalize.py`, `tests/sem_equiv_canonicalize_test.py`.

2. **Repat-T2 (`feat-native-stack-slot-split`)**:
   - Repatriate non-escaping flat stack-frame slot splitting into `lib/passes/stack/NativeStackFrame.cpp` (`runNativeStackFrameCleanup`, executed at the end of `register-interface-rewrite` after all call/stack-arg rewrites).
   - For a `notdec_stack.native` (`[N x i8]` `AllocaInst`) that **strictly does not escape** (no `ptrtoint`, no call arg other than `notdec.register.native_frame.keep`, no dynamic GEP, no stored pointer value, no `phi`/`select`/`ret`, no `memcpy`/`memset`/volatile/atomic):
     - Collect all constant-offset byte intervals `[off, off + size)` accessed by `LoadInst`/`StoreInst`.
     - Partition accesses into disjoint, non-overlapping slots where every access to a slot has the exact same offset, byte size, and scalar/pointer type (`isIntegerTy()`, `isFloatingPointTy()`, or `isPointerTy()`).
     - For each qualifying slot, create an independent entry-block `alloca T` and redirect all `load`/`store` instructions of that slot to the new `alloca`.
     - Run `llvm::PromoteMemToReg` on all newly created promotable allocas (using a fresh `llvm::DominatorTree`), lifting non-escaping local frame scalars/spills directly into clean SSA values & PHIs.
   - Add `SplitNonEscapingSlots` / `PromotedSplitSlots` counters to `NativeStackFrameCleanupSummary` and positive/negative unit tests in `tests/native_register_stack_test.cpp`.
   - **Allowed files**: `include/notdec-bin2llvm/passes/stack/NativeStackFrame.h`, `lib/passes/stack/NativeStackFrame.cpp`, `tests/native_register_stack_test.cpp`.

3. **Repat-T3 (`feat-native-pointer-recovery`)**:
   - Repatriate `ptrtoint -> add/sub/select/phi -> inttoptr` pointer provenance recovery into `lib/passes/register/NativeRegisterPostRewritePeephole.cpp` (`runNativeRegisterPostRewritePeephole`, executed at `post-rewrite-peephole` before `final-cleanup` and final `instcombine`).
   - Trace integer values (width == pointer size in addrspace 0) derived from `PtrToIntInst` (addrspace 0) through:
     - `PtrToIntInst` (`%i = ptrtoint ptr %p to iW` → `%p`);
     - `add iW` (one pointer-derived operand + one non-pointer integer offset → `getelementptr i8, ptr %p, iW %off`, non-`inbounds` for soundness);
     - `sub iW` (LHS pointer-derived + RHS non-pointer integer offset → `getelementptr i8, ptr %p, iW (0 - %off)`);
     - `select i1` (both arms pointer-derived, or one pointer-derived and one constant `0` → `select i1 %c, ptr %t, ptr %f`);
     - `phi iW` (all incoming values pointer-derived or constant `0`, supporting loop pointer-induction cycles via fixed-point validation).
   - Only materialize replacement GEP/select/PHI nodes on demand for chains that actually reach an `IntToPtrInst` (addrspace 0), replacing the `IntToPtrInst` with the recovered `ptr` and erasing the dead `IntToPtrInst`.
   - Add `PointerChainsRecovered` counter to `NativeRegisterPostRewritePeepholeSummary` and positive/negative unit tests in `tests/native_register_peephole_test.cpp`.
   - **Allowed files**: `include/notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h`, `lib/passes/register/NativeRegisterPostRewritePeephole.cpp`, `tests/native_register_peephole_test.cpp`.

## Deferred to Next Batch
- `.rodata` read-only constant symbolization (requires careful design of `NativeLinkedImage` static section emission vs symbol naming/alignment).
- `BSR` zero-input preservation (`randperm_bound`, 3x) & auditing/retiring Phase 3 `augmentShapesForCrossRegisterEntryVarArgTails`.

---

## Execution Log
- [x] **Repat-T3 (`feat-native-pointer-recovery`, `788f115`)**: Merged (linear fast-forward). Implemented two-stage `recoverPtrToIntChains` (optimistic fixed-point + `PtrToIntInst` forward reachability + on-demand `PtrChainMaterializer` emitting non-`inbounds` `getelementptr i8`, `select ptr`, `phi ptr`) in `lib/passes/register/NativeRegisterPostRewritePeephole.cpp` (+507 lines) + 5 positive/negative unit tests in `tests/native_register_peephole_test.cpp` (+318 lines). Verified `native_register_peephole_test` (45/45 pass, exit 0).
- [x] **Repat-T1 (`fix-canon-ext-fnptr-decl`, `d5a95be`)**: Merged (linear fast-forward). Fixed `CanonContext` in `scripts/sem_equiv/canonicalize.py` (+141/-21 lines) to emit `declare` for external function symbols referenced directly outside callee position (e.g. `ptrtoint (ptr @strcmp to i64)` emitted natively by C++ `P0-T2`), preferring GT declarations and guarding against defined/global collisions, plus 2 unit tests in `tests/sem_equiv_canonicalize_test.py` (+144 lines). Verified `sem_equiv_canonicalize_test.py` (39/39 pass, exit 0).
- [x] **Repat-T2 (`feat-native-stack-slot-split`, `d7b2536`)**: Merged (linear fast-forward). Implemented `splitNonEscapingNativeStackSlots` (strict escape tracking, constant-offset non-overlapping slot grouping, independent `alloca T` splitting, dead GEP/bitcast cleanup, and `llvm::PromoteMemToReg`) in `lib/passes/stack/NativeStackFrame.cpp` (+285 lines) + 4 positive/negative unit tests in `tests/native_register_stack_test.cpp` (+339/-1 lines). Verified `native_register_stack_test` (86/86 pass, exit 0).
