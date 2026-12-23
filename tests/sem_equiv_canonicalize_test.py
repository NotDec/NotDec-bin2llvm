#!/usr/bin/env python3

"""Unit tests for sem_equiv canonicalize indirect-call and synthetic
.rodata jump-table handling (``scripts/sem_equiv/canonicalize.py``).

Soundness invariants covered here: indirect calls are aligned to a
GT signature only when the match is unique and ABI-compatible --
arguments are never fabricated, trailing extra lifted arguments are
dropped only for a unique non-vararg GT signature compatible with
the leading prefix (mirroring the direct-call DROP path), and
ambiguous/missing-arg/mismatched calls stay untouched -- and
synthetic .rodata tables referenced via
``add %idx, BASE`` are materialized over their full span (bounded by
the next .rodata object / section end), including embedded NUL and
negative-offset entries.

Also covered: SysV-slot internal-callee argument binding (skipped
GT slots are padded, but only GT-verified dead params are ever
projected out), GT-verified narrowed-parameter width projection
(only with a GT demanded-width proof *and* tgt-side narrowing
evidence), ``ptr -> void`` return relaxation only at demanded
width 0, O0 single-store non-escaping ``alloca`` tracing in
demanded-bits analysis (escaping/multi-store/full-use slots keep
the full width), and bounded same-module GT callee inlining
(``apply_gt_tail_inline``: GT's own unique, non-recursive,
non-vararg, in-budget definition is inlined into the GT src module
only when tgt no longer calls the callee; every guard failure --
tgt still calls, no/conflicting definition, vararg, recursion,
over-budget, signature mismatch -- leaves GT untouched).
"""

from __future__ import annotations

import importlib.util
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import types
import unittest
from unittest import mock
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from sem_equiv import canonicalize  # noqa: E402

_NSV_MODULE = None


def _nsv():
    global _NSV_MODULE
    if _NSV_MODULE is None:
        path = ROOT / "scripts" / "native-sem-equiv-verify.py"
        spec = importlib.util.spec_from_file_location("nsv_under_test", str(path))
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        _NSV_MODULE = mod
    return _NSV_MODULE


def make_ctx(gt_text, gt_name="f", level="A", objects=None, section_data=None):
    cd = types.SimpleNamespace(
        matched_by_lifted={},
        matched_by_gt={},
        func_name_by_addr={},
        elf={"funcs_by_addr": {}, "funcs_by_name": {}, "dwarf_by_addr": {}},
        objects=objects or [],
        section_data=section_data or {},
        lifted_globals={},
        lifted_declares={},
        lifted_defines={},
        lifted_datalayout=None,
        single_gt_bc=None,
        manifest=None,
    )
    return canonicalize.CanonContext(cd, gt_name, gt_text, level)


def joined(lines):
    return "\n".join(lines)


# --- indirect calls -----------------------------------------------------

def test_indirect_i64_args_to_ptr_return_unchanged() -> None:
    gt = """
define double @f(ptr %0, ptr %1, ptr %2) {
  %r = call double %2(ptr %0, ptr %1)
  ret double %r
}
"""
    ctx = make_ctx(gt)
    line = "  %r = call double %fp(i64 %a, i64 %b)"
    ctx._current_body_lines = [line, "  ret double %r"]
    out = ctx.transform_indirect_call_line(line, set())
    text = joined(out)
    assert "inttoptr i64 %a to ptr" in text
    assert "inttoptr i64 %b to ptr" in text
    assert re.search(r"%r = call double %fp\(ptr %canon\.cv\d+, ptr %canon\.cv\d+\)", text)
    assert ctx.stats["indirect_calls_aligned"] == 1


def test_indirect_i64_to_i32_arg_and_i32_return_to_i64() -> None:
    gt = """
define i32 @f(ptr %0, ptr %1, ptr %2) {
  %r = call i32 %2(ptr %0, ptr %1)
  ret i32 %r
}
"""
    # three-arg variant also exercises i64 -> i32 trunc adaptation
    gt3 = """
define i32 @f(ptr %0, ptr %1, i32 %2, ptr %3) {
  %r = call i32 %3(ptr %0, ptr %1, i32 %2)
  ret i32 %r
}
"""
    ctx = make_ctx(gt3)
    line = "  %r = call i64 %fp(i64 %a, i64 %b, i64 %c)"
    ctx._current_body_lines = [line, "  ret i64 %r"]
    out = ctx.transform_indirect_call_line(line, set())
    text = joined(out)
    assert "trunc i64 %c to i32" in text
    assert re.search(
        r"%canon\.res\d+ = call i32 %fp\(ptr %canon\.cv\d+, ptr %canon\.cv\d+, i32 %canon\.cv\d+\)",
        text)
    assert re.search(r"%r = zext i32 %canon\.res\d+ to i64", text)

    ctx2 = make_ctx(gt)
    line2 = "  %r = call i64 %fp(i64 %a, i64 %b)"
    ctx2._current_body_lines = [line2, "  ret i64 %r"]
    text2 = joined(ctx2.transform_indirect_call_line(line2, set()))
    assert re.search(r"%r = zext i32 %canon\.res\d+ to i64", text2)


def test_indirect_tail_void_ptr_i64() -> None:
    gt = """
define void @f(ptr %0, ptr %1) {
  tail call void %1(ptr %0, i64 8)
  ret void
}
"""
    ctx = make_ctx(gt)
    line = "  tail call void %fp(i64 %a, i64 %b)"
    ctx._current_body_lines = [line, "  ret void"]
    out = ctx.transform_indirect_call_line(line, set())
    text = joined(out)
    assert "inttoptr i64 %a to ptr" in text
    assert re.search(r"^\s*tail call void %fp\(ptr %canon\.cv\d+, i64 %b\)$", text, re.M)


def test_indirect_return_ptr_to_i64() -> None:
    gt = """
define ptr @f(ptr %0) {
  %r = call ptr %0(ptr %0)
  ret ptr %r
}
"""
    ctx = make_ctx(gt)
    line = "  %r = call i64 %fp(i64 %a)"
    ctx._current_body_lines = [line, "  ret i64 %r"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert re.search(r"%canon\.res\d+ = call ptr %fp\(ptr %canon\.cv\d+\)", text)
    assert re.search(r"%r = ptrtoint ptr %canon\.res\d+ to i64", text)


def test_indirect_ambiguous_signatures_left_untouched() -> None:
    # Two distinct GT indirect signatures of the same arity; an i64
    # lifted argument is ABI-compatible with both ptr and i32, so the
    # match is ambiguous and the call must not be rewritten.
    gt = """
define void @f(ptr %0, i32 %1) {
  call void %0(ptr %0)
  call void %0(i32 %1)
  ret void
}
"""
    ctx = make_ctx(gt)
    line = "  call void %fp(i64 %x)"
    ctx._current_body_lines = [line, "  ret void"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert "call void %fp(i64 %x)" in text
    assert ctx.stats["indirect_calls_aligned"] == 0
    assert ctx.stats["indirect_calls_unadapted"] >= 1


def test_indirect_arity_mismatch_left_untouched() -> None:
    # GT arity 2 vs lifted arity 1 or 0: never fabricate a missing
    # argument.
    gt = """
define void @f(ptr %0, ptr %1, ptr %2) {
  call void %2(ptr %0, ptr %1)
  ret void
}
"""
    for line in ("  call void %fp(i64 %x)",
                 "  call void %fp()"):
        ctx = make_ctx(gt)
        ctx._current_body_lines = [line, "  ret void"]
        text = joined(ctx.transform_indirect_call_line(line, set()))
        assert line.strip() in text
        assert "null" not in text.split("call void %fp(")[1].split(")")[0]
        assert ctx.stats["indirect_calls_aligned"] == 0
        assert ctx.stats["indirect_calls_unadapted"] >= 1


def test_indirect_tail_extra_args_dropped_positive_c5() -> None:
    # Unique 2-arg non-vararg GT indirect signature vs a 5-arg lifted
    # indirect call (dirfirst_check shape): the trailing 3 lifter
    # register artefacts are dropped and the leading prefix is adapted
    # to the GT parameter types.
    gt = """
define i32 @f(ptr %0, ptr %1, ptr %2) {
  %r = tail call i32 %2(ptr noundef nonnull %0, ptr noundef nonnull %1)
  ret i32 %r
}
"""
    ctx = make_ctx(gt)
    line = ("  %r = tail call i64 %fp(i64 %a, i64 %b, i64 %c, "
            "i64 %d, i64 %e)")
    ctx._current_body_lines = [line, "  ret i64 %r"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert ctx.stats["indirect_calls_aligned"] == 1
    assert ctx.stats["indirect_calls_unadapted"] == 0
    assert ctx.stats["indirect_tail_args_dropped"] == 3
    call_lines = [l for l in text.splitlines() if "call i32 %fp(" in l]
    assert len(call_lines) == 1, text
    assert re.search(
        r"%canon\.res\d+ = tail call i32 %fp\(ptr %canon\.cv\d+, "
        r"ptr %canon\.cv\d+\)$", call_lines[0]), text
    assert "i64" not in call_lines[0]
    assert "inttoptr i64 %a to ptr" in text
    assert "inttoptr i64 %b to ptr" in text
    assert re.search(r"%r = zext i32 %canon\.res\d+ to i64", text)

    # End-to-end build emits module-level IR accepted by LLVM 22 verify.
    ctx2 = make_ctx(gt)
    body = [
        "  %callee = inttoptr i64 %c to ptr",
        "  %r = tail call i64 %callee(i64 %a, i64 %b, i64 %c, "
        "i64 7, i64 9)",
        "  ret i64 %r",
    ]
    lifted_sig = {
        "ret": "i64", "cc": None, "vararg": False,
        "params": [{"type": "i64", "name": "%a", "attrs": ""},
                   {"type": "i64", "name": "%b", "attrs": ""},
                   {"type": "i64", "name": "%c", "attrs": ""}],
        "param_types": ["i64", "i64", "i64"],
    }
    gt_sig = {
        "ret": "i32", "cc": None, "vararg": False,
        "params": [{"type": "ptr", "name": "%0", "attrs": ""},
                   {"type": "ptr", "name": "%1", "attrs": ""},
                   {"type": "ptr", "name": "%2", "attrs": ""}],
        "param_types": ["ptr", "ptr", "ptr"],
    }
    built = ctx2.build(lifted_sig, body, gt_sig)
    assert re.search(
        r"tail call i32 %callee\(ptr %canon\.cv\d+, ptr %canon\.cv\d+\)",
        built), built
    assert ctx2.stats["indirect_calls_aligned"] == 1
    assert ctx2.stats["indirect_calls_unadapted"] == 0
    assert ctx2.stats["indirect_tail_args_dropped"] == 3
    _llvm22_opt_verify(built)


def test_indirect_tail_ambiguous_signatures_left_untouched() -> None:
    # Two distinct GT indirect signatures of different arities are both
    # prefix-compatible with the lifted 5-arg call: ambiguity rejects.
    gt = """
define void @f(ptr %0, ptr %1, ptr %2, ptr %3) {
  call void %0(ptr %1, ptr %2)
  call void %1(ptr %1, ptr %2, ptr %3)
  ret void
}
"""
    ctx = make_ctx(gt)
    line = "  call void %fp(i64 %a, i64 %b, i64 %c, i64 %d, i64 %e)"
    ctx._current_body_lines = [line, "  ret void"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert line.strip() in text
    assert ctx.stats["indirect_calls_aligned"] == 0
    assert ctx.stats["indirect_calls_unadapted"] >= 1


def test_indirect_tail_prefix_type_mismatch_left_untouched() -> None:
    # Every one of the first N leading arguments must be ABI-compatible
    # with the N GT parameters; a mismatch anywhere in the prefix
    # rejects the rewrite even when trailing extras exist.
    gt = """
define void @f(ptr %0, double %1, ptr %2) {
  call void %2(ptr %0, double %1)
  ret void
}
"""
    for line in (
            "  call void %fp(double %a, i64 %b, i64 %c, i64 %d)",
            "  call void %fp(i64 %a, float %b, i64 %c, i64 %d)"):
        ctx = make_ctx(gt)
        ctx._current_body_lines = [line, "  ret void"]
        text = joined(ctx.transform_indirect_call_line(line, set()))
        assert line.strip() in text
        assert ctx.stats["indirect_calls_aligned"] == 0
        assert ctx.stats["indirect_calls_unadapted"] >= 1


def test_indirect_tail_vararg_not_dropped_negative() -> None:
    # B1: GT has both a 2-arg non-vararg signature and a 2-fixed-arg
    # vararg signature; the lifted call has 5 args.  The competing
    # vararg signature means the trailing args may be vararg payload,
    # so the call must stay untouched instead of dropping to the
    # 2-arg non-vararg signature.
    gt = """
define void @f(ptr %0, ptr %1, ptr %2) {
  call void %0(ptr %1, ptr %2)
  call void (ptr, ptr, ...) %1(ptr %0, ptr %2)
  ret void
}
"""
    ctx = make_ctx(gt)
    line = ("  call void %fp(i64 %a, i64 %b, i64 %c, i64 %d, "
            "i64 %e)")
    ctx._current_body_lines = [line, "  ret void"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert line.strip() in text
    assert ctx.stats["indirect_calls_aligned"] == 0
    assert ctx.stats["indirect_calls_unadapted"] >= 1
    assert ctx.stats["indirect_tail_args_dropped"] == 0


def test_indirect_tail_b2_longer_signature_veto_negative() -> None:
    # B2: GT has 2-arg and 5-arg signatures while the lifted call has
    # 4 args.  The longer (5-arg) GT signature vetoes any match, so the
    # call must not be silently cropped/downgraded to the 2-arg one.
    gt = """
define void @f(ptr %0, ptr %1, ptr %2, ptr %3, ptr %4, ptr %5) {
  call void %0(ptr %1, ptr %2)
  call void %0(ptr %1, ptr %2, ptr %3, ptr %4, ptr %5)
  ret void
}
"""
    ctx = make_ctx(gt)
    line = "  call void %fp(i64 %a, i64 %b, i64 %c, i64 %d)"
    ctx._current_body_lines = [line, "  ret void"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert line.strip() in text
    assert ctx.stats["indirect_calls_aligned"] == 0
    assert ctx.stats["indirect_calls_unadapted"] >= 1
    assert ctx.stats["indirect_tail_args_dropped"] == 0


def test_indirect_tail_b3_exact_arity_incompatible_no_downgrade() -> None:
    # B3: GT has a 2-arg (ptr, ptr) signature plus an incompatible
    # 5-arg signature while the lifted call has 5 i64 args.  The exact
    # arity matches exist but none is compatible, so the match must
    # fail instead of downgrading to the shorter 2-arg signature.
    gt_param_mismatch = """
define void @f(ptr %0, ptr %1, double %2, double %3, double %4, double %5, double %6) {
  call void %0(ptr %1, ptr %0)
  call void %1(double %2, double %3, double %4, double %5, double %6)
  ret void
}
"""
    gt_ret_mismatch = """
define double @f(ptr %0, ptr %1, ptr %2, i64 %3, i64 %4, i64 %5, ptr %fp2, ptr %fp5) {
  %r2 = call i64 %fp2(ptr %1, ptr %2)
  %r5 = call double %fp5(ptr %0, ptr %1, i64 %3, i64 %4, i64 %5)
  ret double %r5
}
"""
    for gt, line, ret_line in (
            (gt_param_mismatch,
             "  call void %fp(i64 %a, i64 %b, i64 %c, i64 %d, i64 %e)",
             "  ret void"),
            (gt_ret_mismatch,
             "  %r = call i64 %fp(i64 %a, i64 %b, i64 %c, i64 %d, "
             "i64 %e)",
             "  ret i64 %r")):
        ctx = make_ctx(gt)
        ctx._current_body_lines = [line, ret_line]
        text = joined(ctx.transform_indirect_call_line(line, set()))
        assert line.strip() in text
        assert ctx.stats["indirect_calls_aligned"] == 0
        assert ctx.stats["indirect_calls_unadapted"] >= 1
        assert ctx.stats["indirect_tail_args_dropped"] == 0


def test_indirect_exact_arity_priority_positive() -> None:
    # Exact arity wins over a shorter GT signature: with GT signatures
    # of arity 2 and 5 and a lifted call of arity 5, align to the 5-arg
    # signature without dropping any arguments.
    gt = """
define i64 @f(ptr %0, ptr %1, i64 %2, i64 %3, i64 %4, ptr %fp2, ptr %fp5) {
  call void %fp2(ptr %0, ptr %1)
  %r = call i64 %fp5(ptr %0, ptr %1, i64 %2, i64 %3, i64 %4)
  ret i64 %r
}
"""
    ctx = make_ctx(gt)
    line = ("  %r = call i64 %fp(i64 %a, i64 %b, i64 %c, i64 %d, "
            "i64 %e)")
    ctx._current_body_lines = [line, "  ret i64 %r"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert ctx.stats["indirect_calls_aligned"] == 1
    assert ctx.stats["indirect_calls_unadapted"] == 0
    assert ctx.stats["indirect_tail_args_dropped"] == 0
    assert re.search(
        r"%r = call i64 %fp\(ptr %canon\.cv\d+, ptr %canon\.cv\d+, "
        r"i64 %c, i64 %d, i64 %e\)$", text), text
    assert "inttoptr i64 %a to ptr" in text
    assert "inttoptr i64 %b to ptr" in text


def test_indirect_tail_mixed_float_int_drop_positive() -> None:
    # Mixed float/int prefix: GT (double, ptr) vs lifted
    # (double, i64, i64) aligns the first two args and drops the one
    # trailing lifter artefact.
    gt = """
define double @f(ptr %0, double %1, ptr %2) {
  %r = call double %2(double %1, ptr %0)
  ret double %r
}
"""
    ctx = make_ctx(gt)
    line = "  %r = call double %fp(double %a, i64 %b, i64 %c)"
    ctx._current_body_lines = [line, "  ret double %r"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert ctx.stats["indirect_calls_aligned"] == 1
    assert ctx.stats["indirect_calls_unadapted"] == 0
    assert ctx.stats["indirect_tail_args_dropped"] == 1
    assert "inttoptr i64 %b to ptr" in text
    assert re.search(
        r"%r = call double %fp\(double %a, ptr %canon\.cv\d+\)$", text), text
    assert "i64 %c" not in text.split("call double %fp(")[1].splitlines()[0]


def test_indirect_musttail_signature_change_left_untouched() -> None:
    # ``musttail`` cannot drop arguments or change the return/parameter
    # types, vararg-ness, or calling convention; any such rewrite is
    # skipped to keep the call verifier-valid.
    gt = """
define i32 @f(ptr %0, ptr %1, ptr %2) {
  %r = tail call i32 %2(ptr %0, ptr %1)
  ret i32 %r
}
"""
    gt_fastcc = """
define i32 @f(ptr %0, ptr %1, ptr %2) {
  %r = tail call fastcc i32 %2(ptr %0, ptr %1)
  ret i32 %r
}
"""
    gt_vararg = """
define void @f(ptr %0, ptr %1) {
  call void (ptr, ...) %1(ptr %0)
  ret void
}
"""
    cases = (
        # Extra args would be dropped.
        (gt,
         "  %r = musttail call i64 %fp(i64 %a, i64 %b, i64 %c, "
         "i64 %d, i64 %e)", "  ret i64 %r"),
        # Parameter types would change (i64 -> ptr).
        (gt, "  %r = musttail call i32 %fp(i64 %a, i64 %b)",
         "  ret i32 %r"),
        # Return type would change (i64 -> i32).
        (gt, "  %r = musttail call i64 %fp(ptr %a, ptr %b)",
         "  ret i64 %r"),
        # Calling convention would change (ccc -> fastcc).
        (gt_fastcc, "  %r = musttail call i32 %fp(ptr %a, ptr %b)",
         "  ret i32 %r"),
        # Vararg-ness would change (fixed -> vararg type list).
        (gt_vararg, "  musttail call void %fp(ptr %a)", "  ret void"),
    )
    for case_gt, line, ret_line in cases:
        ctx = make_ctx(case_gt)
        ctx._current_body_lines = [line, ret_line]
        text = joined(ctx.transform_indirect_call_line(line, set()))
        assert line.strip() in text
        assert ctx.stats["indirect_calls_aligned"] == 0
        assert ctx.stats["indirect_calls_unadapted"] >= 1
        assert ctx.stats["indirect_tail_args_dropped"] == 0


def test_indirect_float_mismatch_left_untouched() -> None:
    gt = """
define void @f(double %0) {
  call void %0(double %0)
  ret void
}
"""
    ctx = make_ctx(gt)
    line = "  call void %fp(i64 %x)"
    ctx._current_body_lines = [line, "  ret void"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert "call void %fp(i64 %x)" in text
    assert ctx.stats["indirect_calls_aligned"] == 0


def test_indirect_void_drop_guard() -> None:
    gt = """
define void @f(ptr %0, ptr %1) {
  call void %1(ptr %0)
  ret void
}
"""
    line = "  %r = call i64 %fp(i64 %a)"
    # Live non-return use: dropping to a fabricated zero is unsound,
    # so the call stays untouched.
    ctx = make_ctx(gt)
    ctx._current_body_lines = [line, "  %y = add i64 %r, 1", "  ret void"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert "call i64 %fp(i64 %a)" in text
    assert ctx.stats["indirect_calls_aligned"] == 0

    # Only use is the lifted body's return, which the GT-void wrapper
    # discards: dropping the result is sound (call_addfn shape).
    ctx = make_ctx(gt)
    ctx._current_body_lines = [line, "  ret i64 %r"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert re.search(r"call void %fp\(ptr %canon\.cv\d+\)", text)
    assert "%r = call" not in text
    assert ctx.dropped_call_results.get("%r") == "i64"
    assert ctx.stats["indirect_calls_aligned"] == 1


def test_indirect_alignment_only_at_level_a() -> None:
    gt = """
define void @f(ptr %0, ptr %1) {
  call void %1(ptr %0)
  ret void
}
"""
    ctx = make_ctx(gt, level="B")
    line = "  call void %fp(i64 %a)"
    ctx._current_body_lines = [line, "  ret void"]
    text = joined(ctx.transform_indirect_call_line(line, set()))
    assert "call void %fp(i64 %a)" in text
    assert ctx.stats["indirect_calls_aligned"] == 0


def test_indirect_build_routing() -> None:
    gt = """
define double @f(ptr %0, ptr %1) {
  %r = call double %1(ptr %0, ptr %0)
  ret double %r
}
"""
    ctx = make_ctx(gt)
    body = [
        "  %r = call double %fp(i64 %a, i64 %b)",
        "  ret double %r",
    ]
    lifted_sig = {
        "ret": "double", "cc": None, "vararg": False,
        "params": [{"type": "i64", "name": "%a", "attrs": ""},
                   {"type": "i64", "name": "%b", "attrs": ""}],
        "param_types": ["i64", "i64"],
    }
    gt_sig = {
        "ret": "double", "cc": None, "vararg": False,
        "params": [{"type": "ptr", "name": "%0", "attrs": ""},
                   {"type": "ptr", "name": "%1", "attrs": ""}],
        "param_types": ["ptr", "ptr"],
    }
    text = ctx.build(lifted_sig, body, gt_sig)
    assert re.search(r"call double %fp\(ptr %canon\.cv\d+, ptr %canon\.cv\d+\)", text)


def test_ptr_lift_store_provenance() -> None:
    # A pointer stored to a spill slot as i64 ptrtoint and loaded back
    # as i64 -> inttoptr loses provenance for Alive2; when the slot
    # never escapes and every store is a direct ptrtoint of a
    # pointer, the store is lifted to a typed ptr store.
    text = """
define i32 @f(ptr %0, ptr %1) {
entry:
  %slot = alloca i64, align 8
  %w = ptrtoint ptr %0 to i64
  store i64 %w, ptr %slot, align 8
  %v = load i64, ptr %slot, align 8
  %fp = inttoptr i64 %v to ptr
  %r = call i32 %fp(ptr %1)
  ret i32 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_store_lifted") == 1
    assert stats.get("fix3_load_lifted") == 1
    assert "store ptr %0, ptr %slot" in out
    assert "load ptr, ptr %slot" in out
    assert "store i64 %w, ptr %slot" not in out

    # A non-ptrtoint store to the same slot disqualifies the lift.
    text2 = text.replace("  %v = load i64, ptr %slot, align 8",
                         "  store i64 0, ptr %slot, align 8\n"
                         "  %v = load i64, ptr %slot, align 8")
    out2, stats2 = canonicalize.apply_ptr_lift(text2)
    assert not stats2.get("fix3_store_lifted")
    assert not stats2.get("fix3_load_lifted")
    assert "store ptr %0, ptr %slot" not in out2
    assert "load ptr" not in out2

    # An escaping slot use (address passed to a call) disqualifies it.
    text3 = text.replace("  %r = call i32 %fp(ptr %1)",
                         "  call void @use(ptr %slot)\n"
                         "  %r = call i32 %fp(ptr %1)")
    out3, stats3 = canonicalize.apply_ptr_lift(text3)
    assert not stats3.get("fix3_store_lifted")
    assert not stats3.get("fix3_load_lifted")
    assert "store ptr %0, ptr %slot" not in out3
    assert "load ptr" not in out3


def test_ptr_lift_load_add_reverse_reach_and_failsafe_c2() -> None:
    # load -> add -> inttoptr: the load result must be reached by the
    # reverse result->operand closure, then lifted only after the slot's
    # stores qualify.
    text = """
declare i32 @g(ptr)

define i32 @f(ptr %0) {
entry:
  %slot = alloca i64, align 8
  %w = ptrtoint ptr %0 to i64
  store i64 %w, ptr %slot, align 8
  %v = load i64, ptr %slot, align 8
  %a = add i64 %v, 8
  %p = inttoptr i64 %a to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_load_lifted") == 1, stats
    assert stats.get("fix3_store_lifted") == 1, stats
    assert stats.get("fix3_gep_lifted") == 1, stats
    assert stats.get("fix3_inttoptr_eliminated") == 1, stats
    assert "store ptr %0, ptr %slot" in out
    assert "load ptr, ptr %slot" in out
    assert re.search(
        r"%v2bptr\d+_a = getelementptr i8, ptr %v2bptr\d+_v, i64 8",
        out), out
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)

    # An already ``store ptr`` slot also qualifies (no rewrite needed).
    ptr_slot = """
declare i32 @g(ptr)

define i32 @f(ptr %0) {
entry:
  %slot = alloca ptr, align 8
  store ptr %0, ptr %slot, align 8
  %v = load i64, ptr %slot, align 8
  %a = add i64 %v, 8
  %p = inttoptr i64 %a to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_ptr, stats_ptr = canonicalize.apply_ptr_lift(ptr_slot)
    assert stats_ptr.get("fix3_load_lifted") == 1, stats_ptr
    assert not stats_ptr.get("fix3_store_lifted"), stats_ptr
    assert "load ptr, ptr %slot" in out_ptr
    assert "store ptr %0, ptr %slot" in out_ptr
    _llvm22_opt_verify(out_ptr)

    # Fail-safe: a non-ptrtoint ``store i64`` disqualifies the slot; no
    # isolated ``load ptr`` may be emitted (would read a pointer with no
    # provenance), so the original i64 load + inttoptr chain survives.
    bad = """
declare i32 @g(ptr)

define i32 @f(ptr %0) {
entry:
  %slot = alloca i64, align 8
  %w = ptrtoint ptr %0 to i64
  store i64 %w, ptr %slot, align 8
  store i64 0, ptr %slot, align 8
  %v = load i64, ptr %slot, align 8
  %a = add i64 %v, 8
  %p = inttoptr i64 %a to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_bad, stats_bad = canonicalize.apply_ptr_lift(bad)
    assert not stats_bad.get("fix3_load_lifted"), stats_bad
    assert not stats_bad.get("fix3_store_lifted"), stats_bad
    assert "load ptr" not in out_bad
    assert "store ptr" not in out_bad
    assert "load i64, ptr %slot" in out_bad
    assert "inttoptr i64 %a to ptr" in out_bad
    _llvm22_opt_verify(out_bad)

    # Same fail-safe on a direct load -> inttoptr chain.
    direct_bad = """
declare i32 @g(ptr)

define i32 @f(ptr %0) {
entry:
  %slot = alloca i64, align 8
  store i64 0, ptr %slot, align 8
  %v = load i64, ptr %slot, align 8
  %p = inttoptr i64 %v to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_direct, stats_direct = canonicalize.apply_ptr_lift(direct_bad)
    assert not stats_direct.get("fix3_load_lifted"), stats_direct
    assert "load ptr" not in out_direct
    assert "inttoptr i64 %v to ptr" in out_direct
    _llvm22_opt_verify(out_direct)


def test_ptr_lift_slot_qualification_and_reaches_precision_c2() -> None:
    # Negative: an i64 global loaded via ``load i64`` + add + inttoptr
    # is not a pointer object (GT declares ``global i64``): never lift.
    text_global_i64 = """
@off = internal global i64 16
declare i32 @g(ptr)

define i32 @f() {
entry:
  %o = load i64, ptr @off, align 8
  %a = add i64 %o, 8
  %p = inttoptr i64 %a to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_global_i64)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr @off" in out, out
    assert "%p = inttoptr i64 %a to ptr" in out, out
    _llvm22_opt_verify(out)

    # Positive: an explicitly ``global ptr`` symbol proves pointer
    # contents without any store in the function.
    text_global_ptr = """
@stdout = external global ptr
declare i32 @g(ptr)

define i32 @f() {
entry:
  %o = load i64, ptr @stdout, align 8
  %p = inttoptr i64 %o to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_gp, stats_gp = canonicalize.apply_ptr_lift(text_global_ptr)
    assert stats_gp.get("fix3_load_lifted") == 1, stats_gp
    assert "load ptr, ptr @stdout" in out_gp, out_gp
    assert re.search(r"call i32 @g\(ptr %v2bptr\d+_o\)", out_gp), out_gp
    _llvm22_opt_verify(out_gp)
    ok, opt_gp, err = canonicalize.opt_pass(out_gp, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_gp, opt_gp
    _llvm22_opt_verify(opt_gp)

    # Negative: local slots without any provable pointer store are
    # rejected (alloca with zero stores, and a function-parameter ptr).
    text_no_store = """
declare i32 @g(ptr)

define i32 @f() {
entry:
  %slot = alloca i64, align 8
  %o = load i64, ptr %slot, align 8
  %p = inttoptr i64 %o to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_ns, stats_ns = canonicalize.apply_ptr_lift(text_no_store)
    assert not stats_ns.get("fix3_load_lifted"), stats_ns
    assert "load ptr" not in out_ns, out_ns
    assert "load i64, ptr %slot" in out_ns, out_ns
    _llvm22_opt_verify(out_ns)

    text_param_slot = """
declare i32 @g(ptr)

define i32 @f(ptr %src) {
entry:
  %o = load i64, ptr %src, align 8
  %p = inttoptr i64 %o to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_ps, stats_ps = canonicalize.apply_ptr_lift(text_param_slot)
    assert not stats_ps.get("fix3_load_lifted"), stats_ps
    assert "load ptr" not in out_ps, out_ps
    _llvm22_opt_verify(out_ps)

    # Reverse reach precision: a load feeding only an icmp / select i1
    # condition is not a pointer branch value and must not be lifted
    # (select follows only its two branch values; icmp is not followed).
    text_cond_only = """
declare i32 @g(ptr)

define i32 @f(ptr %0, ptr %1, ptr %2, i1 %c) {
entry:
  %slot = alloca ptr, align 8
  store ptr %2, ptr %slot, align 8
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i64
  %v = load i64, ptr %slot, align 8
  %cmp = icmp eq i64 %v, 0
  %s = select i1 %c, i64 %w0, i64 %w1
  %p = inttoptr i64 %s to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_cond, stats_cond = canonicalize.apply_ptr_lift(text_cond_only)
    assert not stats_cond.get("fix3_load_lifted"), stats_cond
    assert "load ptr" not in out_cond, out_cond
    assert "load i64, ptr %slot" in out_cond, out_cond
    assert stats_cond.get("fix3_select_lifted") == 1, stats_cond
    assert "select i1 %c, ptr" in out_cond, out_cond
    _llvm22_opt_verify(out_cond)

    # A select branch value that is itself a pointer load is still
    # reached (only the i1 condition is excluded).
    text_select_branch = """
declare i32 @g(ptr)

define i32 @f(ptr %0, ptr %1, i1 %c) {
entry:
  %slot = alloca ptr, align 8
  store ptr %0, ptr %slot, align 8
  %v = load i64, ptr %slot, align 8
  %w = ptrtoint ptr %1 to i64
  %s = select i1 %c, i64 %v, i64 %w
  %p = inttoptr i64 %s to ptr
  %r = call i32 @g(ptr %p)
  ret i32 %r
}
"""
    out_sb, stats_sb = canonicalize.apply_ptr_lift(text_select_branch)
    assert stats_sb.get("fix3_load_lifted") == 1, stats_sb
    assert stats_sb.get("fix3_select_lifted") == 1, stats_sb
    assert "load ptr, ptr %slot" in out_sb, out_sb
    assert "select i1 %c, ptr" in out_sb, out_sb
    _llvm22_opt_verify(out_sb)


def test_ptr_lift_trusted_struct_heap_slot_positive() -> None:
    # ``triple_free`` shape: a GT wrapper pointer parameter (struct/heap
    # pointer) is used both as the load address and as a pointer call
    # argument; its ``load i64`` must be lifted to ``load ptr`` so the
    # ``inttoptr`` feeding ``free`` disappears.
    triple = """
declare void @free(ptr)

define void @triple_free(ptr %gt_arg0) {
entry:
  %canon.wrap3 = ptrtoint ptr %gt_arg0 to i64
  %unique_df00_819 = load i64, ptr %gt_arg0, align 1
  %canon.cv1 = inttoptr i64 %unique_df00_819 to ptr
  call void @free(ptr %canon.cv1)
  call void @free(ptr nonnull %gt_arg0)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(triple)
    assert stats.get("fix3_load_lifted") == 1, stats
    assert stats.get("fix3_inttoptr_eliminated") == 1, stats
    assert not stats.get("fix3_store_lifted"), stats
    # apply_ptr_lift inserts a parallel ``load ptr`` and rewrites the call
    # site to the fresh pointer; the original i64 load/inttoptr stay
    # textually valid until opt removes them.
    assert "load ptr, ptr %gt_arg0" in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "%canon.cv1 = inttoptr i64 %unique_df00_819 to ptr" in out, out
    assert re.search(
        r"call void @free\(ptr %v2bptr\d+_unique_df00_819\)", out), out
    assert "call void @free(ptr %canon.cv1)" not in out, out
    assert "call void @free(ptr nonnull %gt_arg0)" in out, out
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "load ptr, ptr %gt_arg0" in opt_out, opt_out
    assert "load i64, ptr %gt_arg0" not in opt_out, opt_out
    assert "inttoptr" not in opt_out, opt_out
    _llvm22_opt_verify(opt_out)

    # ``src_to_dest_free`` shape: the loaded slot is a GEP field pointer
    # derived from the trusted wrapper pointer parameter.
    src_dst = """
declare void @free(ptr)

define void @src_to_dest_free(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 16
  %unique_df00 = load i64, ptr %field, align 1
  %p = inttoptr i64 %unique_df00 to ptr
  call void @free(ptr %p)
  call void @free(ptr %gt_arg0)
  ret void
}
"""
    out2, stats2 = canonicalize.apply_ptr_lift(src_dst)
    assert stats2.get("fix3_load_lifted") == 1, stats2
    assert stats2.get("fix3_inttoptr_eliminated") == 1, stats2
    assert "load ptr, ptr %field" in out2, out2
    assert "load i64, ptr %field" in out2, out2
    assert "%p = inttoptr i64 %unique_df00 to ptr" in out2, out2
    assert re.search(
        r"call void @free\(ptr %v2bptr\d+_unique_df00\)", out2), out2
    assert "call void @free(ptr %p)" not in out2, out2
    _llvm22_opt_verify(out2)
    ok2, opt_out2, err2 = canonicalize.opt_pass(out2, "instcombine,dce")
    assert ok2, err2
    assert "load ptr, ptr %field" in opt_out2, opt_out2
    assert "load i64, ptr %field" not in opt_out2, opt_out2
    assert "inttoptr" not in opt_out2, opt_out2
    _llvm22_opt_verify(opt_out2)

    # ``save_to_hold_area`` shape: an explicitly ``global ptr`` slot with
    # a ptrtoint-derived i64 store written through the symbolized
    # ``inttoptr(ptrtoint(@global))`` address.  Both the load and that
    # store are upgraded together, preserving pointer provenance.
    hold = """
@hold_area = external hidden global ptr, align 8
declare void @free(ptr)

define void @save_to_hold_area(ptr %gt_arg0) {
entry:
  %canon.wrap2 = ptrtoint ptr %gt_arg0 to i64
  %v = load i64, ptr @hold_area, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  store i64 %canon.wrap2, ptr inttoptr (i64 ptrtoint (ptr @hold_area to i64) to ptr), align 1
  ret void
}
"""
    out3, stats3 = canonicalize.apply_ptr_lift(hold)
    assert stats3.get("fix3_load_lifted") == 1, stats3
    assert stats3.get("fix3_store_lifted") == 1, stats3
    assert "load ptr, ptr @hold_area" in out3, out3
    assert "load i64, ptr @hold_area" in out3, out3
    assert "%p = inttoptr i64 %v to ptr" in out3, out3
    assert re.search(r"call void @free\(ptr %v2bptr\d+_v\)", out3), out3
    assert "call void @free(ptr %p)" not in out3, out3
    assert "store ptr %gt_arg0, ptr @hold_area" in out3, out3
    assert "store i64 %canon.wrap2" not in out3, out3
    _llvm22_opt_verify(out3)
    ok3, opt_out3, err3 = canonicalize.opt_pass(out3, "instcombine,dce")
    assert ok3, err3
    assert "load ptr, ptr @hold_area" in opt_out3, opt_out3
    assert "load i64, ptr @hold_area" not in opt_out3, opt_out3
    assert "inttoptr" not in opt_out3, opt_out3
    assert "store ptr %gt_arg0, ptr @hold_area" in opt_out3, opt_out3
    _llvm22_opt_verify(opt_out3)


def test_ptr_lift_trusted_slot_negative_guards() -> None:
    # An untrusted pointer parameter (not a ``%gt_argN`` GT wrapper
    # argument) stays rejected even when it has a pointer call use:
    # arbitrary lifter ``ptr`` parameters are not pointer-content proof.
    untrusted = """
declare void @free(ptr)

define void @f(ptr %src) {
entry:
  %v = load i64, ptr %src, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  call void @free(ptr %src)
  ret void
}
"""
    out_u, stats_u = canonicalize.apply_ptr_lift(untrusted)
    assert not stats_u.get("fix3_load_lifted"), stats_u
    assert "load ptr" not in out_u, out_u
    assert "load i64, ptr %src" in out_u, out_u
    assert "inttoptr i64 %v to ptr" in out_u, out_u
    _llvm22_opt_verify(out_u)

    # A trusted pointer parameter with a non-pointer i64 store (mixed
    # integer-writing slot) is still disqualified: no isolated load ptr
    # may be emitted and no partial store rewrite applied.
    mixed = """
declare void @free(ptr)

define void @f(ptr %gt_arg0, ptr %gt_arg1) {
entry:
  store ptr %gt_arg1, ptr %gt_arg0, align 8
  store i64 0, ptr %gt_arg0, align 8
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out_m, stats_m = canonicalize.apply_ptr_lift(mixed)
    assert not stats_m.get("fix3_load_lifted"), stats_m
    assert not stats_m.get("fix3_store_lifted"), stats_m
    assert "load i64, ptr %gt_arg0" in out_m, out_m
    assert "store ptr %gt_arg1, ptr %gt_arg0" in out_m, out_m
    assert "store i64 0, ptr %gt_arg0" in out_m, out_m
    assert "inttoptr i64 %v to ptr" in out_m, out_m
    _llvm22_opt_verify(out_m)

    # A global ptr slot written with an integer constant is likewise
    # rejected (only provable pointer stores may be upgraded).
    bad_global = """
@hold_area = external hidden global ptr, align 8
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %v = load i64, ptr @hold_area, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  store i64 0, ptr inttoptr (i64 ptrtoint (ptr @hold_area to i64) to ptr), align 1
  ret void
}
"""
    out_g, stats_g = canonicalize.apply_ptr_lift(bad_global)
    assert not stats_g.get("fix3_load_lifted"), stats_g
    assert not stats_g.get("fix3_store_lifted"), stats_g
    assert "load i64, ptr @hold_area" in out_g, out_g
    assert "inttoptr i64 %v to ptr" in out_g, out_g
    _llvm22_opt_verify(out_g)

    # A trusted pointer slot with a pointer-consuming call before the
    # load is not proven pointer-only at the load site: conservative
    # rejection (the call may have mutated the memory meanwhile).
    call_before = """
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  call void @free(ptr %gt_arg0)
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out_c, stats_c = canonicalize.apply_ptr_lift(call_before)
    assert not stats_c.get("fix3_load_lifted"), stats_c
    assert "load i64, ptr %gt_arg0" in out_c, out_c
    assert "inttoptr i64 %v to ptr" in out_c, out_c
    _llvm22_opt_verify(out_c)

    # A trusted-derived GEP slot with an in-function integer store is
    # rejected as well.
    gep_mixed = """
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 16
  store i64 0, ptr %field, align 8
  %v = load i64, ptr %field, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out_gm, stats_gm = canonicalize.apply_ptr_lift(gep_mixed)
    assert not stats_gm.get("fix3_load_lifted"), stats_gm
    assert "load i64, ptr %field" in out_gm, out_gm
    assert "inttoptr i64 %v to ptr" in out_gm, out_gm
    _llvm22_opt_verify(out_gm)


def test_ptr_lift_cfg_reachability_guards_b1() -> None:
    # A call after the load in textual order still reaches the load
    # through the loop backedge, so the slot may be mutated between
    # iterations and lifting must be rejected.
    loop_memset = r"""
declare void @free(ptr)
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)

define void @f(ptr %gt_arg0, i1 %c) {
entry:
  br label %loop
loop:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  call void @llvm.memset.p0.i64(ptr %gt_arg0, i8 0, i64 8, i1 false)
  br i1 %c, label %loop, label %exit
exit:
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(loop_memset)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    assert "call void @llvm.memset.p0.i64(ptr %gt_arg0" in out, out
    _llvm22_opt_verify(out)

    # Non-loop CFG where block C appears textually after load block L:
    # entry -> C -> L makes the call in C reach the load in L even
    # though its line index is larger.
    block_order = r"""
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {
entry:
  br label %C
L:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
C:
  call void @foo(ptr %gt_arg0)
  br label %L
}
"""
    out2, stats2 = canonicalize.apply_ptr_lift(block_order)
    assert not stats2.get("fix3_load_lifted"), stats2
    assert "load ptr" not in out2, out2
    assert "load i64, ptr %gt_arg0" in out2, out2
    assert "inttoptr i64 %v to ptr" in out2, out2
    _llvm22_opt_verify(out2)


def test_ptr_lift_alias_closure_guards_b2() -> None:
    # Any non-pointer store through a GEP-derived alias of the trusted
    # slot disqualifies the lift.
    gep_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 0
  store i64 42, ptr %field, align 8
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(gep_store)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)

    # Same integer store through a bitcast alias.
    bitcast_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %alias = bitcast ptr %gt_arg0 to ptr
  store i64 42, ptr %alias, align 8
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out2, stats2 = canonicalize.apply_ptr_lift(bitcast_store)
    assert not stats2.get("fix3_load_lifted"), stats2
    assert "load ptr" not in out2, out2
    assert "load i64, ptr %gt_arg0" in out2, out2
    assert "inttoptr i64 %v to ptr" in out2, out2
    _llvm22_opt_verify(out2)

    # Same integer store through a ptrtoint -> inttoptr alias.
    roundtrip_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %w = ptrtoint ptr %gt_arg0 to i64
  %alias = inttoptr i64 %w to ptr
  store i64 42, ptr %alias, align 8
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out3, stats3 = canonicalize.apply_ptr_lift(roundtrip_store)
    assert not stats3.get("fix3_load_lifted"), stats3
    assert "load ptr" not in out3, out3
    assert "load i64, ptr %gt_arg0" in out3, out3
    assert "inttoptr i64 %v to ptr" in out3, out3
    _llvm22_opt_verify(out3)

    # A call through a GEP alias before the load can mutate the slot
    # and must be rejected by the CFG reachability guard.
    gep_call = r"""
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 16
  call void @foo(ptr %field)
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out4, stats4 = canonicalize.apply_ptr_lift(gep_call)
    assert not stats4.get("fix3_load_lifted"), stats4
    assert "load ptr" not in out4, out4
    assert "load i64, ptr %gt_arg0" in out4, out4
    assert "inttoptr i64 %v to ptr" in out4, out4
    _llvm22_opt_verify(out4)


def test_ptr_lift_cfg_same_line_label_and_catchret_b1() -> None:
    # A same-line label + terminator (``M: br label %L``): the
    # instruction after the colon stays in block M, so the edge
    # M -> L makes the pre-load call in entry reach L and reject.
    same_line = r"""
declare void @free(ptr)
declare void @bar(ptr)

define void @f(ptr %gt_arg0) {
entry:
  call void @bar(ptr %gt_arg0)
  br label %M
M: br label %L
L:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(same_line)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)

    # EH terminators: ``catchret from %cp to label %L`` is a real CFG
    # edge, so the call in the handler before catchret reaches the
    # load in L and must reject the lift.
    eh_catchret = r"""
declare i32 @__gxx_personality_v0(...)
declare void @free(ptr)
declare void @foo(ptr)
declare void @bar(ptr)

define void @f(ptr %gt_arg0) personality ptr @__gxx_personality_v0 {
entry:
  invoke void @foo(ptr %gt_arg0)
          to label %exit unwind label %catch.sw
catch.sw:
  %cs = catchswitch within none [label %handler] unwind to caller
handler:
  %cp = catchpad within %cs []
  call void @bar(ptr %gt_arg0)
  catchret from %cp to label %L
L:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
exit:
  ret void
}
"""
    out2, stats2 = canonicalize.apply_ptr_lift(eh_catchret)
    assert not stats2.get("fix3_load_lifted"), stats2
    assert "load ptr" not in out2, out2
    assert "load i64, ptr %gt_arg0" in out2, out2
    assert "inttoptr i64 %v to ptr" in out2, out2
    _llvm22_opt_verify(out2)


def test_ptr_lift_cfg_multiline_invoke_catchswitch_b1() -> None:
    # Multi-line invoke continuation (``to label %normal`` / ``unwind
    # label %lpad``) plus an SSA-result ``%cs = catchswitch ... [label
    # %handler]`` are real CFG edges.  The call before the invoke in
    # entry reaches the load inside %handler through entry -> lpad ->
    # handler, with no helper call in the handler itself; lifting must
    # be rejected.
    eh = r"""
declare i32 @__gxx_personality_v0(...)
declare void @free(ptr)
declare void @foo(ptr)
declare void @bar(ptr)

define void @f(ptr %gt_arg0) personality ptr @__gxx_personality_v0 {
entry:
  call void @foo(ptr %gt_arg0)
  invoke void @bar(ptr %gt_arg0)
          to label %normal
          unwind label %lpad
normal:
  ret void
lpad:
  %cs = catchswitch within none [label %handler] unwind to caller
handler:
  %cp = catchpad within %cs []
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  catchret from %cp to label %normal
}
"""
    out, stats = canonicalize.apply_ptr_lift(eh)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)


def test_ptr_lift_cfg_callbr_result_b1() -> None:
    # A callbr with an SSA result (``%r = callbr ...``) still has a CFG
    # edge to its label target %L; the pre-call in entry reaches the
    # load in %L, so lifting must be rejected.
    text = r"""
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {
entry:
  call void @foo(ptr %gt_arg0)
  %r = callbr i32 asm "", "=r,!i"() to label %L [label %fallback]
fallback:
  ret void
L:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)


def test_ptr_lift_cfg_comment_and_asm_string_ignored_b1() -> None:
    # ``label %L`` inside a comment or an inline-asm string is not a CFG
    # edge: %L is unreachable from entry, so the pre-call in entry does
    # not reach the load and lifting stays legal.
    text = r"""
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {
entry:
  call void @foo(ptr %gt_arg0)
  call void asm sideeffect "label %L", ""()
  br label %exit ; label %L
exit:
  ret void
L:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_load_lifted") == 1, stats
    assert "load ptr, ptr %gt_arg0" in out, out
    _llvm22_opt_verify(out)


def test_ptr_lift_reverse_root_and_sibling_alias_b2() -> None:
    # Load through a GEP field while the root ``%gt_arg0`` carries a
    # non-pointer store: reverse-root alias closure must cover the base.
    base_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 0
  store i64 42, ptr %gt_arg0, align 8
  %v = load i64, ptr %field, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(base_store)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %field" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)

    # Pre-load call through the base slot also disqualifies the lift.
    base_call = r"""
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 0
  call void @foo(ptr %gt_arg0)
  %v = load i64, ptr %field, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out2, stats2 = canonicalize.apply_ptr_lift(base_call)
    assert not stats2.get("fix3_load_lifted"), stats2
    assert "load ptr" not in out2, out2
    assert "load i64, ptr %field" in out2, out2
    assert "inttoptr i64 %v to ptr" in out2, out2
    _llvm22_opt_verify(out2)

    # Sibling alias (two GEP fields of the same root): store through
    # the sibling must also be covered by the root-based closure.
    sibling_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 16
  %sib = getelementptr i8, ptr %gt_arg0, i64 8
  store i64 42, ptr %sib, align 8
  %v = load i64, ptr %field, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out3, stats3 = canonicalize.apply_ptr_lift(sibling_store)
    assert not stats3.get("fix3_load_lifted"), stats3
    assert "load ptr" not in out3, out3
    assert "load i64, ptr %field" in out3, out3
    assert "inttoptr i64 %v to ptr" in out3, out3
    _llvm22_opt_verify(out3)

    # Positive: freeing the root only after the load with no loop
    # backedge stays legal (src_to_dest_free shape).
    root_free_after = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %field = getelementptr i8, ptr %gt_arg0, i64 16
  %v = load i64, ptr %field, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  call void @free(ptr %gt_arg0)
  ret void
}
"""
    out4, stats4 = canonicalize.apply_ptr_lift(root_free_after)
    assert stats4.get("fix3_load_lifted") == 1, stats4
    assert "load ptr, ptr %field" in out4, out4
    _llvm22_opt_verify(out4)


def test_ptr_lift_ptrtoint_arith_alias_b2() -> None:
    # ptrtoint -> add -> inttoptr must stay in the alias closure and
    # reject an integer store through the reconstructed pointer.
    arith_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  %w = ptrtoint ptr %gt_arg0 to i64
  %w2 = add i64 %w, 8
  %a = inttoptr i64 %w2 to ptr
  store i64 42, ptr %a, align 8
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(arith_store)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)

    # Same via trunc/zext/xor integer propagation.
    cast_arith_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  %w = ptrtoint ptr %gt_arg0 to i64
  %t = trunc i64 %w to i32
  %z = zext i32 %t to i64
  %w2 = xor i64 %z, 8
  %a = inttoptr i64 %w2 to ptr
  store i64 42, ptr %a, align 8
  ret void
}
"""
    out2, stats2 = canonicalize.apply_ptr_lift(cast_arith_store)
    assert not stats2.get("fix3_load_lifted"), stats2
    assert "load ptr" not in out2, out2
    assert "load i64, ptr %gt_arg0" in out2, out2
    _llvm22_opt_verify(out2)

    # Integer propagation through select/freeze also re-enters
    # ptr_aliases via inttoptr.
    select_arith_store = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0, i1 %c) {
entry:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  %w = ptrtoint ptr %gt_arg0 to i64
  %w2 = add i64 %w, 8
  %s = select i1 %c, i64 %w2, i64 %w2
  %f = freeze i64 %s
  %a = inttoptr i64 %f to ptr
  store i64 42, ptr %a, align 8
  ret void
}
"""
    out3, stats3 = canonicalize.apply_ptr_lift(select_arith_store)
    assert not stats3.get("fix3_load_lifted"), stats3
    assert "load ptr" not in out3, out3
    assert "load i64, ptr %gt_arg0" in out3, out3
    _llvm22_opt_verify(out3)


def test_ptr_lift_freeze_and_general_select_alias_b2() -> None:
    # freeze ptr %gt_arg0 derives a pointer alias; a call through it
    # before the load must reject the lift.
    freeze_call = r"""
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %f = freeze ptr %gt_arg0
  call void @foo(ptr %f)
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(freeze_call)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %gt_arg0" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)

    # select with a poison arm must still join ptr_aliases so the
    # integer store through the selected pointer is rejected.
    select_poison = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0, i1 %c) {
entry:
  %s = select i1 %c, ptr %gt_arg0, ptr poison
  store i64 42, ptr %s, align 8
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out2, stats2 = canonicalize.apply_ptr_lift(select_poison)
    assert not stats2.get("fix3_load_lifted"), stats2
    assert "load ptr" not in out2, out2
    assert "load i64, ptr %gt_arg0" in out2, out2
    _llvm22_opt_verify(out2)

    # General select spelling: undef/null arms plus a metadata
    # attachment must not be missed either.
    select_undef_meta = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0, i1 %c) {
entry:
  %s = select i1 %c, ptr %gt_arg0, ptr undef, !annotation !0
  store i64 42, ptr %s, align 8
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
!0 = !{!"note"}
"""
    out3, stats3 = canonicalize.apply_ptr_lift(select_undef_meta)
    assert not stats3.get("fix3_load_lifted"), stats3
    assert "load ptr" not in out3, out3
    assert "load i64, ptr %gt_arg0" in out3, out3
    _llvm22_opt_verify(out3)


def test_ptr_lift_select_slot_bidirectional_alias_b2() -> None:
    # The lifted load uses a select-of-ptrs slot: bidirectional alias
    # closure must walk from %p up to both arms (%gt_arg0/%gt_arg1) and
    # see the integer store through %gt_arg0, rejecting the lift.
    text = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0, ptr %gt_arg1, i1 %c) {
entry:
  %p = select i1 %c, ptr %gt_arg0, ptr %gt_arg1
  store ptr %gt_arg1, ptr %p, align 8
  store i64 42, ptr %gt_arg0, align 8
  %v = load i64, ptr %p, align 1
  %q = inttoptr i64 %v to ptr
  call void @free(ptr %q)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %p" in out, out
    assert "%q = inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)


def test_ptr_lift_phi_ptr_slot_bidirectional_alias_b2() -> None:
    # Same upward/sibling closure for a phi-ptr slot.
    text = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0, ptr %gt_arg1, i1 %c) {
entry:
  br i1 %c, label %b1, label %b2
b1:
  br label %join
b2:
  br label %join
join:
  %p = phi ptr [ %gt_arg0, %b1 ], [ %gt_arg1, %b2 ]
  store ptr %gt_arg1, ptr %p, align 8
  store i64 42, ptr %gt_arg0, align 8
  %v = load i64, ptr %p, align 1
  %q = inttoptr i64 %v to ptr
  call void @free(ptr %q)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %p" in out, out
    assert "%q = inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)


def test_ptr_lift_inttoptr_arith_slot_bidirectional_alias_b2() -> None:
    # The lifted load slot is inttoptr(and(ptrtoint(%gt_arg0), -1)):
    # bidirectional closure must walk up through the integer alias chain
    # to %gt_arg0 and see its integer store, rejecting the lift.
    text = r"""
declare void @free(ptr)

define void @f(ptr %gt_arg0, ptr %gt_arg1) {
entry:
  %w = ptrtoint ptr %gt_arg0 to i64
  %w2 = and i64 %w, -1
  %a = inttoptr i64 %w2 to ptr
  store ptr %gt_arg1, ptr %a, align 8
  store i64 42, ptr %gt_arg0, align 8
  %v = load i64, ptr %a, align 1
  %q = inttoptr i64 %v to ptr
  call void @free(ptr %q)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr %a" in out, out
    assert "%q = inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)


def test_global_declared_ptr_anchor_b4() -> None:
    # A string initializer containing ``global ptr`` is not a global
    # pointer declaration header and must never qualify as a ptr slot.
    fake_string = r"""
@s = private constant [11 x i8] c"global ptr", align 1
declare void @free(ptr)

define void @f() {
entry:
  %v = load i64, ptr @s, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
"""
    out, stats = canonicalize.apply_ptr_lift(fake_string)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr @s" in out, out
    assert "inttoptr i64 %v to ptr" in out, out

    # Valid LLVM spelling of the same string-initializer shape (the
    # \00 makes the 11-byte array size legal).
    fake_valid = fake_string.replace(
        r'c"global ptr"', r'c"global ptr\00"')
    out2, stats2 = canonicalize.apply_ptr_lift(fake_valid)
    assert not stats2.get("fix3_load_lifted"), stats2
    assert "load ptr" not in out2, out2
    assert "load i64, ptr @s" in out2, out2
    assert "inttoptr i64 %v to ptr" in out2, out2
    _llvm22_opt_verify(out2)


def test_ptr_lift_quoted_and_multiline_label_refs_b1() -> None:
    # Quoted labels carrying spaces / commas / closing punctuation are
    # real CFG targets: a non-alias call before the branch reaches the
    # load block and must reject the lift.
    for lbl in ("L x", "L,x", "L)x", "L]x"):
        text = f'''
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {{
entry:
  call void @foo(ptr %gt_arg0)
  br label %"{lbl}"
"{lbl}":
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}}
'''
        out, stats = canonicalize.apply_ptr_lift(text)
        assert not stats.get("fix3_load_lifted"), (lbl, stats)
        assert "load ptr" not in out, (lbl, out)
        assert "load i64, ptr %gt_arg0" in out, (lbl, out)
        assert "inttoptr i64 %v to ptr" in out, (lbl, out)
        _llvm22_opt_verify(out)

    # A terminator split across lines (``br label`` newline ``%L``) is
    # still a CFG edge from entry to L, so the pre-branch call reaches
    # the load and lifting must be rejected.
    multiline = r'''
declare void @free(ptr)
declare void @foo(ptr)

define void @f(ptr %gt_arg0) {
entry:
  call void @foo(ptr %gt_arg0)
  br label
   %L
L:
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
'''
    out_m, stats_m = canonicalize.apply_ptr_lift(multiline)
    assert not stats_m.get("fix3_load_lifted"), stats_m
    assert "load ptr" not in out_m, out_m
    assert "load i64, ptr %gt_arg0" in out_m, out_m
    assert "inttoptr i64 %v to ptr" in out_m, out_m
    _llvm22_opt_verify(out_m)


def test_ptr_lift_phi_const_expr_incoming_b2() -> None:
    # A phi incoming constant expression containing an array type
    # bracket ``[4 x i8]`` and commas must still contribute ``@hold``
    # to the alias closure; the integer store through the selected
    # pointer ``%p`` disqualifies the load lift.
    text = r'''
@hold = external global ptr, align 8
declare void @free(ptr)

define void @f(i1 %c) {
entry:
  br i1 %c, label %b1, label %b2
b1:
  br label %join
b2:
  br label %join
join:
  %p = phi ptr [ getelementptr inbounds ([4 x i8], ptr @hold, i64 0, i64 0), %b1 ], [ getelementptr inbounds ([4 x i8], ptr @hold, i64 0, i64 0), %b2 ]
  store i64 0, ptr %p, align 8
  %v = load i64, ptr @hold, align 8
  %q = inttoptr i64 %v to ptr
  call void @free(ptr %q)
  ret void
}
'''
    out, stats = canonicalize.apply_ptr_lift(text)
    assert not stats.get("fix3_load_lifted"), stats
    assert "load ptr" not in out, out
    assert "load i64, ptr @hold" in out, out
    assert "inttoptr i64 %v to ptr" in out, out
    _llvm22_opt_verify(out)


def test_ptr_lift_select_phi_freeze_constexpr_ptr_roots_b2() -> None:
    # ``ptrtoint (ptr @g to i64)`` nested inside select/phi/freeze
    # operands must mark ``@g`` as a pointer alias root, so the integer
    # store ``store i64 0, ptr @g`` disqualifies the load lift.
    select_text = r'''
@g = external global i64, align 8
@h = external global i64, align 8
declare void @free(ptr)

define void @f(i1 %c) {
entry:
  %w = select i1 %c, i64 ptrtoint (ptr @g to i64), i64 ptrtoint (ptr @h to i64)
  %p = inttoptr i64 %w to ptr
  store ptr @h, ptr %p, align 8
  store i64 0, ptr @g, align 8
  %v = load i64, ptr %p, align 8
  %q = inttoptr i64 %v to ptr
  call void @free(ptr %q)
  ret void
}
'''
    out_s, stats_s = canonicalize.apply_ptr_lift(select_text)
    assert not stats_s.get("fix3_load_lifted"), stats_s
    assert "load ptr" not in out_s, out_s
    assert "store i64 0, ptr @g" in out_s, out_s
    _llvm22_opt_verify(out_s)

    phi_text = r'''
@g = external global i64, align 8
@h = external global i64, align 8
declare void @free(ptr)

define void @f(i1 %c) {
entry:
  br i1 %c, label %b1, label %b2
b1:
  br label %join
b2:
  br label %join
join:
  %w = phi i64 [ ptrtoint (ptr @g to i64), %b1 ], [ ptrtoint (ptr @h to i64), %b2 ]
  %p = inttoptr i64 %w to ptr
  store ptr @h, ptr %p, align 8
  store i64 0, ptr @g, align 8
  %v = load i64, ptr %p, align 8
  %q = inttoptr i64 %v to ptr
  call void @free(ptr %q)
  ret void
}
'''
    out_p, stats_p = canonicalize.apply_ptr_lift(phi_text)
    assert not stats_p.get("fix3_load_lifted"), stats_p
    assert "load ptr" not in out_p, out_p
    _llvm22_opt_verify(out_p)

    freeze_text = r'''
@g = external global i64, align 8
@h = external global i64, align 8
declare void @free(ptr)

define void @f() {
entry:
  %w = freeze i64 ptrtoint (ptr @g to i64)
  %p = inttoptr i64 %w to ptr
  store ptr @h, ptr %p, align 8
  store i64 0, ptr @g, align 8
  %v = load i64, ptr %p, align 8
  %q = inttoptr i64 %v to ptr
  call void @free(ptr %q)
  ret void
}
'''
    out_f, stats_f = canonicalize.apply_ptr_lift(freeze_text)
    assert not stats_f.get("fix3_load_lifted"), stats_f
    assert "load ptr" not in out_f, out_f
    _llvm22_opt_verify(out_f)


def test_ptr_lift_non_alias_unknown_call_guard_b1() -> None:
    # An unknown external call with no alias argument can still write
    # external memory reachable through a zero-store trusted slot; it
    # reaches the load, so the lift is rejected.
    clobber = r'''
declare void @clobber()
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  call void @clobber()
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
'''
    out_c, stats_c = canonicalize.apply_ptr_lift(clobber)
    assert not stats_c.get("fix3_load_lifted"), stats_c
    assert "load ptr" not in out_c, out_c
    assert "load i64, ptr %gt_arg0" in out_c, out_c
    assert "inttoptr i64 %v to ptr" in out_c, out_c
    _llvm22_opt_verify(out_c)

    # A call declared ``memory(readwrite)`` may still write memory and
    # is not on the non-writing allow-list.
    readwrite = r'''
declare void @rw_fn() memory(readwrite)
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  call void @rw_fn()
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
'''
    out_r, stats_r = canonicalize.apply_ptr_lift(readwrite)
    assert not stats_r.get("fix3_load_lifted"), stats_r
    assert "load ptr" not in out_r, out_r
    _llvm22_opt_verify(out_r)

    # Pure/read-only call-site and declaration attributes plus debug /
    # lifetime intrinsics are allowed before the load.
    allowed = r'''
declare void @read_mem_fn() memory(read)
declare void @none_mem_fn() memory(none)
declare void @readnone_fn() readnone
declare void @call_site_pure()
declare void @llvm.lifetime.start.p0(i64, ptr)
declare void @free(ptr)

define void @f(ptr %gt_arg0) {
entry:
  %tmp = alloca i8
  call void @call_site_pure() readonly
  call void @read_mem_fn()
  call void @none_mem_fn()
  call void @readnone_fn()
  call void @llvm.lifetime.start.p0(i64 1, ptr %tmp)
  %v = load i64, ptr %gt_arg0, align 1
  %p = inttoptr i64 %v to ptr
  call void @free(ptr %p)
  ret void
}
'''
    out_a, stats_a = canonicalize.apply_ptr_lift(allowed)
    assert stats_a.get("fix3_load_lifted") == 1, stats_a
    assert "load ptr, ptr %gt_arg0" in out_a, out_a
    _llvm22_opt_verify(out_a)

    # ``triple_free`` shape: ``free(x->field0)`` before loading
    # ``x->field1`` must stay liftable because the direct ``@free`` call
    # carries no alias argument for ``%field1``.
    triple = r'''
declare void @free(ptr)

define void @triple_free(ptr %gt_arg0) {
entry:
  %field0 = getelementptr i8, ptr %gt_arg0, i64 0
  %v0 = load i64, ptr %field0, align 1
  %p0 = inttoptr i64 %v0 to ptr
  call void @free(ptr %p0)
  %field1 = getelementptr i8, ptr %gt_arg0, i64 8
  %v1 = load i64, ptr %field1, align 1
  %p1 = inttoptr i64 %v1 to ptr
  call void @free(ptr %p1)
  call void @free(ptr %gt_arg0)
  ret void
}
'''
    out_t, stats_t = canonicalize.apply_ptr_lift(triple)
    assert stats_t.get("fix3_load_lifted") == 2, stats_t
    assert stats_t.get("fix3_inttoptr_eliminated") == 2, stats_t
    assert "load ptr, ptr %field0" in out_t, out_t
    assert "load ptr, ptr %field1" in out_t, out_t
    assert re.search(r"call void @free\(ptr %v2bptr\d+_v0\)", out_t), out_t
    assert re.search(r"call void @free\(ptr %v2bptr\d+_v1\)", out_t), out_t
    _llvm22_opt_verify(out_t)
    ok, opt_out, err = canonicalize.opt_pass(out_t, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out, opt_out
    assert "load ptr, ptr %gt_arg0" in opt_out, opt_out
    assert "load ptr, ptr %field1" in opt_out, opt_out
    _llvm22_opt_verify(opt_out)


def _llvm22_opt_verify(text):
    """Run LLVM 22 ``opt -passes=verify`` on textual IR."""
    opt = os.path.join(canonicalize.LLVM_BIN_DIR, "opt")
    if not os.path.exists(opt):
        raise RuntimeError(f"LLVM 22 opt not found: {opt}")
    with tempfile.NamedTemporaryFile("w", suffix="_ptrlift.ll", delete=False) as fh:
        fh.write(text)
        path = fh.name
    try:
        r = subprocess.run([opt, "-passes=verify", "-disable-output", path],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
    finally:
        try:
            os.unlink(path)
        except OSError:
            pass


def _assert_block_phis_contiguous(text):
    """Every block's phi instructions must be contiguous at block start."""
    in_block = False
    seen_non_phi = False
    for line in text.splitlines():
        s = line.strip()
        head = s.split(";", 1)[0].strip()
        if head.endswith(":") and not s.startswith(";"):
            in_block = True
            seen_non_phi = False
            continue
        if not in_block or not s or s == "}":
            continue
        is_phi = re.match(
            r'^%(?:"[^"]+"|[A-Za-z0-9_.$-]+)\s*=\s*phi\b', s) is not None
        if is_phi:
            assert not seen_non_phi, f"phi not at block start: {line!r}"
        else:
            seen_non_phi = True


def test_ptr_lift_scc_loop_phi_add() -> None:
    # Loop-carried pointer recurrence: phi <-> add must be lifted as a
    # single SCC even though neither node can be resolved alone.
    text = """
declare i64 @g(ptr)

define i64 @f(ptr %0, i64 %n) {
entry:
  %w = ptrtoint ptr %0 to i64
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %i, %n
  br i1 %done, label %exit, label %latch

latch:
  %i.next = add i64 %i, 1
  %p.next = add i64 %p, %r
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_scc_lifted") == 1, stats
    assert stats.get("fix3_scc_nodes") == 2, stats
    assert stats.get("fix3_inttoptr_eliminated") == 1, stats
    assert re.search(r"%v2bptr\d+_p = phi ptr \[ %0, %entry \]", out), out
    assert re.search(
        r"%v2bptr\d+_p\.next = getelementptr i8, ptr %v2bptr\d+_p, i64 %r",
        out), out
    assert "call i64 @g(ptr %v2bptr" in out, out
    # Pure integer loop %i/%i.next must remain untouched.
    assert "%i = phi i64" in out and "%i.next = add i64 %i, 1" in out
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)


def test_ptr_lift_scc_loop_phi_sub() -> None:
    text = """
declare i64 @g(ptr)

define i64 @f(ptr %0) {
entry:
  %w = ptrtoint ptr %0 to i64
  br label %loop

loop:
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %r, 0
  br i1 %done, label %exit, label %latch

latch:
  %p.next = sub i64 %p, %r
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_scc_lifted") == 1, stats
    assert stats.get("fix3_scc_nodes") == 2, stats
    assert stats.get("fix3_inttoptr_eliminated") == 1, stats
    assert re.search(r"%v2bptr\d+_p = phi ptr \[ %0, %entry \]", out), out
    # ptr - int lowers to GEP with the negated integer offset.
    assert re.search(r"%v2bptr\d+_p\.next = sub i64 0, %r", out), out
    assert re.search(
        r"%v2bptr\d+_p\.next = getelementptr i8, ptr %v2bptr\d+_p, "
        r"i64 %v2bptr\d+_p\.next",
        out), out
    assert "call i64 @g(ptr %v2bptr" in out, out
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)


def test_ptr_lift_scc_fwrite_wait_external_int_phi_offset() -> None:
    # Os/tee::fwrite_wait shape: a loop-carried pointer phi seeded by a
    # ptrtoint is advanced by an external pure-integer loop phi whose
    # values are integer call results (not pointer-derived).  The external
    # integer phi must be accepted as the GEP index so the loop inttoptr
    # is eliminated.
    text = """
declare i64 @fwrite_unlocked(ptr, i64, i64, ptr)
declare void @__assert_fail()

define i1 @fwrite_wait(ptr %buf, i64 %len, ptr %fp) {
entry:
  %w = ptrtoint ptr %buf to i64
  %written0 = call i64 @fwrite_unlocked(ptr %buf, i64 1, i64 %len, ptr %fp)
  %remain0 = sub i64 %len, %written0
  %ok = icmp sgt i64 %remain0, -1
  br i1 %ok, label %loop, label %fail

loop:
  %remain = phi i64 [ %remain.next, %latch ], [ %remain0, %entry ]
  %R15 = phi i64 [ %next, %latch ], [ %w, %entry ]
  %R12 = phi i64 [ %written, %latch ], [ %written0, %entry ]
  %done = icmp eq i64 %remain, 0
  br i1 %done, label %exit, label %latch

latch:
  %next = add i64 %R15, %R12
  %q = inttoptr i64 %next to ptr
  %written = call i64 @fwrite_unlocked(ptr %q, i64 1, i64 %remain, ptr %fp)
  %remain.next = sub i64 %remain, %written
  %again = icmp sgt i64 %remain.next, -1
  br i1 %again, label %loop, label %fail

fail:
  call void @__assert_fail()
  unreachable

exit:
  ret i1 %done
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_scc_lifted") == 1, stats
    assert stats.get("fix3_scc_nodes") == 2, stats
    assert stats.get("fix3_phi_lifted") == 1, stats
    assert stats.get("fix3_gep_lifted") == 1, stats
    assert stats.get("fix3_inttoptr_eliminated") == 1, stats
    assert re.search(
        r"%v2bptr\d+_R15 = phi ptr \[ %v2bptr\d+_next, %latch \], "
        r"\[ %buf, %entry \]", out), out
    assert re.search(
        r"%v2bptr\d+_next = getelementptr i8, ptr %v2bptr\d+_R15, "
        r"i64 %R12", out), out
    assert "call i64 @fwrite_unlocked(ptr %v2bptr" in out, out
    # The external pure-integer phi and original i64 chain stay intact.
    assert "%R12 = phi i64 [ %written, %latch ], [ %written0, %entry ]" in out
    assert "%next = add i64 %R15, %R12" in out
    _assert_block_phis_contiguous(out)
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)


def test_ptr_lift_scc_external_integer_candidate_offset() -> None:
    # An external unresolved candidate (itself a pure-integer loop
    # phi/add SCC) is a safe integer offset: its dependency chain reaches
    # no pointer taint or pointer seed, so lifting the pointer SCC is
    # allowed.
    text = """
declare i64 @g(ptr)

define i64 @f(ptr %0, i1 %c) {
entry:
  %w = ptrtoint ptr %0 to i64
  br label %loop

loop:
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %r, 0
  br i1 %done, label %exit, label %latch

latch:
  %off = phi i64 [ 0, %loop ], [ %off.next, %back ]
  %p.next = add i64 %p, %off
  br i1 %c, label %back, label %loop

back:
  %off.next = add i64 %off, 1
  br label %latch

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_scc_lifted") == 1, stats
    assert stats.get("fix3_scc_nodes") == 2, stats
    assert stats.get("fix3_phi_lifted") == 1, stats
    assert stats.get("fix3_gep_lifted") == 1, stats
    assert stats.get("fix3_inttoptr_eliminated") == 1, stats
    assert re.search(
        r"%v2bptr\d+_p = phi ptr \[ %0, %entry \], "
        r"\[ %v2bptr\d+_p\.next, %latch \]", out), out
    assert re.search(
        r"%v2bptr\d+_p\.next = getelementptr i8, ptr %v2bptr\d+_p, "
        r"i64 %off", out), out
    assert "%off = phi i64 [ 0, %loop ], [ %off.next, %back ]" in out
    assert "%p.next = add i64 %p, %off" in out
    _assert_block_phis_contiguous(out)
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)


def test_ptr_lift_scc_negative_cases() -> None:
    # int - ptr must never be lifted as a pointer.
    text_int_minus_ptr = """
define i64 @f(ptr %0, i64 %n) {
entry:
  %w = ptrtoint ptr %0 to i64
  %x = sub i64 %n, %w
  ret i64 %x
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_int_minus_ptr)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert "getelementptr" not in out
    assert "%x = sub i64 %n, %w" in out
    _llvm22_opt_verify(out)

    # ptr + ptr is not pointer arithmetic either.
    text_ptr_plus_ptr = """
define i64 @f(ptr %0, ptr %1) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i64
  %x = add i64 %w0, %w1
  ret i64 %x
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_ptr_plus_ptr)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert "getelementptr" not in out
    assert "%x = add i64 %w0, %w1" in out
    _llvm22_opt_verify(out)

    # A pointer-derived offset transformed by a bitwise op (and) is still
    # pointer-tainted and must not be lifted as a GEP integer offset.
    text_and_ptr_offset = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i64
  %t = and i64 %w1, -8
  %x = add i64 %w0, %t
  %q = inttoptr i64 %x to ptr
  %r = call i64 @g(ptr %q)
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_and_ptr_offset)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out
    assert "%x = add i64 %w0, %t" in out
    assert "inttoptr i64 %x to ptr" in out
    assert "call i64 @g(ptr %q)" in out
    _llvm22_opt_verify(out)

    # A pure integer loop phi <-> add with no pointer seed must stay
    # entirely untouched.
    text_int_loop = """
define i64 @f(i64 %n) {
entry:
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %done = icmp eq i64 %i, %n
  br i1 %done, label %exit, label %latch

latch:
  %i.next = add i64 %i, 8
  br label %loop

exit:
  ret i64 %i
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_int_loop)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert "%i = phi i64" in out and "%i.next = add i64 %i, 8" in out
    _llvm22_opt_verify(out)

    # Loop-internal int - ptr: the SCC must not lift %p.
    text_loop_int_minus_ptr = """
declare i64 @g(ptr)

define i64 @f(ptr %0, i64 %n) {
entry:
  %w = ptrtoint ptr %0 to i64
  br label %loop

loop:
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %r, 0
  br i1 %done, label %exit, label %latch

latch:
  %p.next = sub i64 %n, %p
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_loop_int_minus_ptr)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert "inttoptr i64 %p to ptr" in out
    assert "%p.next = sub i64 %n, %p" in out
    _llvm22_opt_verify(out)

    # Loop-internal ptr + ptr: both operands carry pointer provenance,
    # so the add is integer addition, never pointer arithmetic.
    text_loop_ptr_plus_ptr = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1) {
entry:
  %w = ptrtoint ptr %0 to i64
  %w2 = ptrtoint ptr %1 to i64
  br label %loop

loop:
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %r, 0
  br i1 %done, label %exit, label %latch

latch:
  %p.next = add i64 %p, %w2
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_loop_ptr_plus_ptr)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert "inttoptr i64 %p to ptr" in out
    assert "%p.next = add i64 %p, %w2" in out
    _llvm22_opt_verify(out)

    # A loop phi mixing in a nonzero integer constant is not a pointer
    # recurrence (inttoptr of that constant loses provenance).
    text_phi_const = """
declare i64 @g(ptr)

define i64 @f(ptr %0, i1 %c0) {
entry:
  %w = ptrtoint ptr %0 to i64
  br i1 %c0, label %alt, label %loop

loop:
  %p = phi i64 [ %w, %entry ], [ 8, %alt ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %r, 0
  br i1 %done, label %exit, label %latch

latch:
  %p.next = add i64 %p, %r
  br label %loop

alt:
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_phi_const)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert "%p = phi i64 [ %w, %entry ], [ 8, %alt ], [ %p.next, %latch ]" in out
    assert "inttoptr i64 %p to ptr" in out
    _llvm22_opt_verify(out)

    # The offset points at an unresolved candidate outside the pointer
    # SCC that belongs to another pointer recurrence: it carries pointer
    # provenance, so it is not a proven integer offset and the consumer
    # pointer SCC must be skipped.
    text_offset_external_ptr_scc = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1) {
entry:
  %w = ptrtoint ptr %0 to i64
  %w2 = ptrtoint ptr %1 to i64
  br label %loop

loop:
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %off = phi i64 [ %w2, %entry ], [ %off.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %r, 0
  br i1 %done, label %exit, label %latch

latch:
  %off.next = add i64 %off, 1
  %p.next = add i64 %p, %off
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_offset_external_ptr_scc)
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert not re.search(r"%v2bptr\d+_p\b", out), out
    assert "%p.next = add i64 %p, %off" in out
    assert "inttoptr i64 %p to ptr" in out
    _llvm22_opt_verify(out)

    # A ptr-tainted loop phi (seed derived from ptrtoint through bitwise
    # ops, not structurally liftable as a pointer recurrence) is still
    # pointer-derived and must not be accepted as an integer offset.
    text_offset_ptr_tainted_phi = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1) {
entry:
  %w = ptrtoint ptr %0 to i64
  %w2 = ptrtoint ptr %1 to i64
  %t = and i64 %w2, -8
  br label %loop

loop:
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %off = phi i64 [ %t, %entry ], [ %off.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %r, 0
  br i1 %done, label %exit, label %latch

latch:
  %off.next = add i64 %off, 1
  %p.next = add i64 %p, %off
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_offset_ptr_tainted_phi)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert "%p.next = add i64 %p, %off" in out
    assert "inttoptr i64 %p to ptr" in out
    _llvm22_opt_verify(out)

    # A loop-carried pointer SCC whose offset is derived from another
    # ptrtoint through xor/lshr must not be lifted.
    text_scc_xor_lshr_offset = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1, i64 %n) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i64
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %p = phi i64 [ %w0, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %i, %n
  br i1 %done, label %exit, label %latch

latch:
  %i.next = add i64 %i, 1
  %t = xor i64 %w1, %r
  %off = lshr i64 %t, 3
  %p.next = add i64 %p, %off
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_scc_xor_lshr_offset)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert "inttoptr i64 %p to ptr" in out
    assert "%off = lshr i64 %t, 3" in out
    assert "%p.next = add i64 %p, %off" in out
    _llvm22_opt_verify(out)


def test_ptr_lift_ptr_taint_negative_cases() -> None:
    # A narrow ptrtoint (i32) zero-extended to i64 still carries pointer
    # bits: it must not be lifted as an integer GEP offset, either in the
    # ordinary fixpoint or inside a pointer SCC.
    text_i32_fix = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i32
  %z = zext i32 %w1 to i64
  %x = add i64 %w0, %z
  %q = inttoptr i64 %x to ptr
  %r = call i64 @g(ptr %q)
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_i32_fix)
    assert stats.get("fix3_ptrtoint_seeds") == 1, stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out
    assert "%x = add i64 %w0, %z" in out
    assert "inttoptr i64 %x to ptr" in out
    _llvm22_opt_verify(out)

    text_i32_scc = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1, i64 %n) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i32
  %z = zext i32 %w1 to i64
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %p = phi i64 [ %w0, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %i, %n
  br i1 %done, label %exit, label %latch

latch:
  %i.next = add i64 %i, 1
  %p.next = add i64 %p, %z
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_i32_scc)
    assert stats.get("fix3_ptrtoint_seeds") == 1, stats
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert "%p.next = add i64 %p, %z" in out
    assert "inttoptr i64 %p to ptr" in out
    _llvm22_opt_verify(out)

    # A compound constant expression containing ptrtoint is also
    # pointer-tainted and must not be lifted as an integer offset.
    text_const_fix = """
declare i64 @g(ptr)
@h = external global i8

define i64 @f(ptr %0) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %x = add i64 %w0, add (i64 ptrtoint (ptr @h to i64), i64 8)
  %q = inttoptr i64 %x to ptr
  %r = call i64 @g(ptr %q)
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_const_fix)
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out
    assert ("%x = add i64 %w0, add (i64 ptrtoint (ptr @h to i64), i64 8)"
            in out)
    assert "inttoptr i64 %x to ptr" in out
    _llvm22_opt_verify(out)

    text_const_scc = """
declare i64 @g(ptr)
@h = external global i8

define i64 @f(ptr %0, i64 %n) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %p = phi i64 [ %w0, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %i, %n
  br i1 %done, label %exit, label %latch

latch:
  %i.next = add i64 %i, 1
  %p.next = add i64 %p, add (i64 ptrtoint (ptr @h to i64), i64 8)
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text_const_scc)
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_gep_lifted"), stats
    assert not stats.get("fix3_phi_lifted"), stats
    assert not stats.get("fix3_inttoptr_eliminated"), stats
    assert "getelementptr" not in out and "phi ptr" not in out
    assert ("%p.next = add i64 %p, add (i64 ptrtoint (ptr @h to i64), i64 8)"
            in out)
    assert "inttoptr i64 %p to ptr" in out
    _llvm22_opt_verify(out)


def test_ptr_lift_scc_select_recurrence() -> None:
    text = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1, i64 %n) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i64
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %p = phi i64 [ %w0, %entry ], [ %p.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %c = icmp eq i64 %r, 0
  %done = icmp eq i64 %i, %n
  br i1 %done, label %exit, label %latch

latch:
  %i.next = add i64 %i, 1
  %sel = select i1 %c, i64 %p, i64 %w1
  %p.next = add i64 %sel, %r
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_scc_lifted") == 1, stats
    assert stats.get("fix3_scc_nodes") == 3, stats
    assert stats.get("fix3_phi_lifted") == 1, stats
    assert stats.get("fix3_select_lifted") == 1, stats
    assert stats.get("fix3_gep_lifted") == 1, stats
    assert stats.get("fix3_inttoptr_eliminated") == 1, stats
    assert re.search(
        r"%v2bptr\d+_p = phi ptr \[ %0, %entry \], "
        r"\[ %v2bptr\d+_p\.next, %latch \]", out), out
    assert re.search(
        r"%v2bptr\d+_sel = select i1 %c, ptr %v2bptr\d+_p, ptr %1",
        out), out
    assert re.search(
        r"%v2bptr\d+_p\.next = getelementptr i8, ptr %v2bptr\d+_sel, "
        r"i64 %r", out), out
    assert "call i64 @g(ptr %v2bptr" in out, out
    _assert_block_phis_contiguous(out)
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)


def test_ptr_lift_non_cyclic_phi_not_counted_as_scc() -> None:
    # A plain diamond merge phi resolved by the fixpoint is not a cyclic
    # SCC and must not inflate fix3_scc_lifted / fix3_scc_nodes.
    text = """
declare i64 @g(ptr)

define i64 @f(ptr %0, ptr %1, i1 %c) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  %w1 = ptrtoint ptr %1 to i64
  br i1 %c, label %left, label %right

left:
  br label %merge

right:
  br label %merge

merge:
  %p = phi i64 [ %w0, %left ], [ %w1, %right ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_phi_lifted") == 1, stats
    assert not stats.get("fix3_scc_lifted"), stats
    assert not stats.get("fix3_scc_nodes"), stats
    assert re.search(
        r"%v2bptr\d+_p = phi ptr \[ %0, %left \], \[ %1, %right \]",
        out), out
    assert "call i64 @g(ptr %v2bptr" in out, out
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)


def test_ptr_lift_scc_dependent_topological() -> None:
    # Two pointer SCCs where the second loop's phi seed is the first
    # loop's phi result: the dependency must be lifted in topological
    # order across SCC rounds.
    text = """
declare i64 @g(ptr)

define i64 @f(ptr %0, i64 %n) {
entry:
  %w0 = ptrtoint ptr %0 to i64
  br label %loop1

loop1:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch1 ]
  %p = phi i64 [ %w0, %entry ], [ %p.next, %latch1 ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %i, %n
  br i1 %done, label %loop2, label %latch1

latch1:
  %i.next = add i64 %i, 1
  %p.next = add i64 %p, %r
  br label %loop1

loop2:
  %j = phi i64 [ 0, %loop1 ], [ %j.next, %latch2 ]
  %p2 = phi i64 [ %p, %loop1 ], [ %p2.next, %latch2 ]
  %q2 = inttoptr i64 %p2 to ptr
  %r2 = call i64 @g(ptr %q2)
  %done2 = icmp eq i64 %j, %n
  br i1 %done2, label %exit, label %latch2

latch2:
  %j.next = add i64 %j, 1
  %p2.next = add i64 %p2, %r2
  br label %loop2

exit:
  ret i64 %r2
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_scc_lifted") == 2, stats
    assert stats.get("fix3_scc_nodes") == 4, stats
    assert stats.get("fix3_phi_lifted") == 2, stats
    assert stats.get("fix3_gep_lifted") == 2, stats
    assert stats.get("fix3_inttoptr_eliminated") == 2, stats
    assert re.search(
        r"%v2bptr\d+_p = phi ptr \[ %0, %entry \], "
        r"\[ %v2bptr\d+_p\.next, %latch1 \]", out), out
    assert re.search(
        r"%v2bptr\d+_p2 = phi ptr \[ %v2bptr\d+_p, %loop1 \], "
        r"\[ %v2bptr\d+_p2\.next, %latch2 \]", out), out
    assert len(re.findall(r"call i64 @g\(ptr %v2bptr\d+", out)) == 2, out
    _assert_block_phis_contiguous(out)
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _llvm22_opt_verify(opt_out)


def test_ptr_lift_scc_phi_insert_between_phis_contiguous() -> None:
    # A lifted `phi ptr` inserted among multiple original `phi i64`
    # instructions must keep all phis contiguous at the block start.
    text = """
declare i64 @g(ptr)

define i64 @f(ptr %0, i64 %n) {
entry:
  %w = ptrtoint ptr %0 to i64
  br label %loop

loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %latch ]
  %p = phi i64 [ %w, %entry ], [ %p.next, %latch ]
  %k = phi i64 [ 7, %entry ], [ %k.next, %latch ]
  %q = inttoptr i64 %p to ptr
  %r = call i64 @g(ptr %q)
  %done = icmp eq i64 %i, %n
  br i1 %done, label %exit, label %latch

latch:
  %i.next = add i64 %i, 1
  %k.next = add i64 %k, 1
  %p.next = add i64 %p, %r
  br label %loop

exit:
  ret i64 %r
}
"""
    out, stats = canonicalize.apply_ptr_lift(text)
    assert stats.get("fix3_scc_lifted") == 1, stats
    assert stats.get("fix3_scc_nodes") == 2, stats
    assert re.search(
        r"%i = phi i64[^\n]*\n"
        r"\s*%v2bptr\d+_p = phi ptr[^\n]*\n"
        r"\s*%p = phi i64[^\n]*\n"
        r"\s*%k = phi i64", out), out
    _assert_block_phis_contiguous(out)
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    assert "inttoptr" not in opt_out
    _assert_block_phis_contiguous(opt_out)
    _llvm22_opt_verify(opt_out)


def test_llvm22_opt_verify_missing_opt_fails_explicitly() -> None:
    orig = canonicalize.LLVM_BIN_DIR
    try:
        canonicalize.LLVM_BIN_DIR = "/nonexistent/llvm22-bin"
        try:
            _llvm22_opt_verify("define void @f() {\n  ret void\n}\n")
        except (AssertionError, RuntimeError):
            pass
        else:
            raise AssertionError("missing LLVM 22 opt must fail explicitly")
    finally:
        canonicalize.LLVM_BIN_DIR = orig


# --- synthetic .rodata ---------------------------------------------------

def _jump_table_ctx():
    base = 0x10000
    vals = [-10684] * 15 + [-10678] * 10 + [-10684] * 7 + [-10678] * 26 \
        + [-10684] * 6 + [-10678] * 26 + [-10684] * 4
    table = b"".join(struct.pack("<i", v) for v in vals)
    assert len(table) == 376
    data = b"\x00" * 16 + table + b"NEXTSYMBOL!!"
    addr = base + 16
    objects = [{"name": "next_obj", "addr": base + 16 + len(table),
                "size": 12, "section": ".rodata"}]
    ctx = make_ctx("define void @f() {\n  ret void\n}\n",
                   objects=objects, section_data={".rodata": (base, data)})
    return ctx, addr, table


def _synthetic_length(def_line):
    m = re.search(r"\[(\d+) x i8\]", def_line)
    assert m is not None
    return int(m.group(1))


def _synthetic_payload(def_line):
    m = re.search(r'c"((?:\\.|[^"\\])*)"', def_line)
    assert m is not None
    return canonicalize.decode_llvm_string(m.group(1))


def test_rodata_jump_table_indexed_sizing() -> None:
    ctx, addr, table = _jump_table_ctx()
    res = ctx.resolve_address(addr, indexed=True)
    assert res["kind"] == "synthetic_rodata"
    # Full table: bounded by the next .rodata object, not the old
    # 64-byte cap, and not truncated at embedded zero bytes.
    assert _synthetic_length(res["def_line"]) == len(table) == 376
    assert _synthetic_payload(res["def_line"]) == table

    # Binary references (not explicitly indexed) are likewise not
    # truncated at 64 bytes.
    ctx2, addr2, table2 = _jump_table_ctx()
    res2 = ctx2.resolve_address(addr2)
    assert _synthetic_length(res2["def_line"]) == len(table2)


def test_rodata_string_stays_short_but_indexed_spans() -> None:
    base = 0x20000
    data = b"hello\x00world\x00" + b"\x00" * 50
    section = {".rodata": (base, data)}

    ctx = make_ctx("define void @f() {\n  ret void\n}\n", section_data=section)
    res = ctx.resolve_address(base)
    assert _synthetic_length(res["def_line"]) == len(b"hello\x00")

    # An indexed reference through the same base must span the whole
    # bounded span, even extending a previously created short string
    # synthetic.
    ctx2 = make_ctx("define void @f() {\n  ret void\n}\n", section_data=section)
    first = ctx2.resolve_address(base)
    assert _synthetic_length(first["def_line"]) == 6
    extended = ctx2.resolve_address(base, indexed=True)
    assert _synthetic_length(extended["def_line"]) == len(data)
    assert _synthetic_payload(extended["def_line"]) == data
    assert ctx2.synthetics[base][1] == len(data)


def test_symbolize_rodata_folds_indexed_jump_table_load() -> None:
    ctx, addr, table = _jump_table_ctx()
    text = f"""
define i32 @f(i64 %idx) {{
entry:
  %idxb = shl nuw nsw i64 %idx, 2
  %addr = add nuw nsw i64 %idxb, {addr}
  %p = inttoptr i64 %addr to ptr
  %v = load i32, ptr %p, align 1
  ret i32 %v
}}
"""
    out, info = canonicalize.symbolize_rodata(text, ctx)
    assert info["stats"].get("rodata_load_folded") == 1
    assert "load i32" not in out
    assert "icmp eq i64 %idx, 0" in out
    assert "select i1" in out
    # First and last table entries (negative i32 offsets) are folded
    # as unsigned i32 constants.
    assert str((-10684) % (1 << 32)) in out
    assert str((-10678) % (1 << 32)) in out
    # The out-of-range fallback is poison, not entry 0: an unguarded
    # index cannot fabricate a proof (guarded tables such as
    # c_ispunct never take the fallback).
    assert "i32 poison" in out
    # The now-unreferenced synthetic global is not materialized at
    # all (Alive2 would approximate away its large initializer).
    assert "__rodata_" not in out


def test_symbolize_rodata_fold_keeps_gep_with_other_uses() -> None:
    # If the GEP result has a use besides the folded load, its
    # definition (and the synthetic global) must be retained.
    ctx, addr, _table = _jump_table_ctx()
    text = f"""
define i32 @f(i64 %idx) {{
entry:
  %idxb = shl nuw nsw i64 %idx, 2
  %addr = add nuw nsw i64 %idxb, {addr}
  %p = inttoptr i64 %addr to ptr
  %v = load i32, ptr %p, align 1
  store i32 %v, ptr %p, align 1
  ret i32 %v
}}
"""
    out, info = canonicalize.symbolize_rodata(text, ctx)
    assert info["stats"].get("rodata_load_folded") == 1
    assert "__rodata_" in out
    assert "getelementptr i8, ptr @__rodata_" in out
    assert "store i32 %v, ptr %p" in out


def test_symbolize_rodata_small_table_not_folded() -> None:
    # Folding is gated to large tables (>128 bytes, the range where
    # Alive2 drops large constant initializers); small synthetic
    # tables keep the ordinary gep+load form.
    base = 0x30000
    table = b"".join(struct.pack("<i", v) for v in range(-10684, -10684 + 8))
    data = table + b"\x00" * 8
    ctx = make_ctx("define void @f() {\n  ret void\n}\n",
                   section_data={".rodata": (base, data)})
    text = f"""
define i32 @f(i64 %idx) {{
entry:
  %idxb = shl nuw nsw i64 %idx, 2
  %addr = add nuw nsw i64 %idxb, {base}
  %p = inttoptr i64 %addr to ptr
  %v = load i32, ptr %p, align 1
  ret i32 %v
}}
"""
    out, info = canonicalize.symbolize_rodata(text, ctx)
    assert not info["stats"].get("rodata_load_folded")
    assert "load i32, ptr %p" in out


# --- SysV-slot internal callee binding (transform_call_line) ----------

def _sysv_plan(lifted_line):
    gt_sig = canonicalize.parse_sig_line(
        "declare i32 @get_permissions(ptr %0, i32 %1, i32 %2, ptr %3)")
    lifted_sig = canonicalize.parse_sig_line(lifted_line)
    return {
        "decl_name": "get_permissions", "decl_line": None, "aligned": True,
        "internal": True, "ret": "i32",
        "param_types": list(gt_sig["param_types"]), "vararg": False,
        "cc": None, "noreturn": False, "gt_sig": gt_sig,
        "lifted_sig": lifted_sig, "gt_tail_types": {},
    }


def test_sysv_internal_callee_binding_and_fix2_projection() -> None:
    # Lifted FUN_10740 keeps only the RDX/RCX slots (GT indices 2/3);
    # binding must place its arguments there and pad the skipped
    # leading GT params (0/1) with null/0, after which apply_fix2
    # projects 0/1 out because dead_map verifies them dead in GT.
    gt = """
declare i32 @get_permissions(ptr, i32, i32, ptr)
define i32 @f(ptr %0, i32 %1, ptr %2, i32 %3, i32 %4) {
  ret i32 0
}
"""
    ctx = make_ctx(gt)
    ctx.plans["FUN_10740"] = _sysv_plan(
        "define i32 @FUN_10740(i32 %RDX.arg, i64 %RCX.arg) {")
    line = "  %r = call i32 @FUN_10740(i32 %mode, i64 %ctxraw)"
    text = joined(ctx.transform_call_line(line, set()))
    assert "inttoptr i64 %ctxraw to ptr" in text
    assert re.search(
        r"call i32 @get_permissions\(ptr null, i32 0, i32 %mode, "
        r"ptr %canon\.cv\d+\)", text)
    assert ctx.stats.get("sysv_callee_binding") == 1

    li_text = ("declare i32 @get_permissions(ptr, i32, i32, ptr)\n"
               "define i32 @f() {\n" + text + "  ret i32 %r\n}\n")
    gt_text = ("declare i32 @get_permissions(ptr, i32, i32, ptr)\n"
               "define i32 @f() {\n"
               "  %gr = call i32 @get_permissions(ptr %src, i32 %desc, "
               "i32 %mode, ptr %ctx)\n  ret i32 %gr\n}\n")
    # Positive: GT-verified dead params 0/1 are projected everywhere.
    g2, l2, s2 = canonicalize.apply_fix2(
        gt_text, li_text, "f", {"get_permissions": [0, 1]})
    assert "declare i32 @get_permissions(i32, ptr)" in g2
    assert "declare i32 @get_permissions(i32, ptr)" in l2
    assert s2.get("fix2_proj_get_permissions") == 2
    assert re.search(r"call i32 @get_permissions\(i32 %mode, ptr %canon\.cv\d+\)", l2)
    # Negative soundness: with no dead proof (empty dead_map) the
    # padded skipped positions are NOT projected away -- fabricating
    # EQ for non-dead params must never happen.
    g3, l3, s3 = canonicalize.apply_fix2(gt_text, li_text, "f", {})
    assert "declare i32 @get_permissions(ptr, i32, i32, ptr)" in g3
    assert "declare i32 @get_permissions(ptr, i32, i32, ptr)" in l3
    assert not s3.get("fix2_params_projected")


def test_sysv_binding_fallback_without_register_names() -> None:
    # Lifted params without SysV register names keep the positional
    # binding (no slot is guessed).
    gt = """
declare i32 @get_permissions(ptr, i32, i32, ptr)
define i32 @f(ptr %0, i32 %1, ptr %2, i32 %3, i32 %4) {
  ret i32 0
}
"""
    ctx = make_ctx(gt)
    ctx.plans["FUN_10740"] = _sysv_plan(
        "define i32 @FUN_10740(i32 %a, i64 %b) {")
    line = "  %r = call i32 @FUN_10740(i32 %mode, i64 %ctxraw)"
    text = joined(ctx.transform_call_line(line, set()))
    assert ctx.stats.get("sysv_callee_binding", 0) == 0
    # positional: live args land in slots 0/1, trailing slots padded
    assert re.search(r"@get_permissions\(ptr %canon\.cv\d+, i32 %canon\.cv\d+, "
                     r"i32 0, ptr null\)", text)


# --- ptr -> void return relaxation ---------------------------------------

def test_decide_unified_ptr_to_void() -> None:
    # Positive: ptr GT return, lifted void, nothing demanded.
    assert canonicalize.decide_unified("ptr", "void", 0, False) == (
        "void", "ptr->void", False)
    assert canonicalize.decide_unified("i64", "void", 0, False) == (
        "void", "i64->void", False)
    # Negative: any demanded bits (or never-relax) keeps the GT type.
    assert canonicalize.decide_unified("ptr", "void", 32, False)[0] == "ptr"
    assert canonicalize.decide_unified("ptr", "void", 0, True)[0] == "ptr"
    # nstrftime shape: demanded 32 bits, lifted void -> must not relax.
    assert canonicalize.decide_unified("i64", "void", 32, False)[0] == "i64"
    assert canonicalize.decide_unified("i64", "void", 32, False)[2] is True


def test_decide_unified_never_zeroes_demanded_void_return() -> None:
    # ``print_type_indicator``-shaped: GT returns i1 (``bool``) but the
    # lifted body drops the return value (``void``) while callers still
    # observe one bit.  Relaxing to ``void``/0 here would fabricate an
    # EQ; the GT type must be kept and the over-pruning flagged.
    unified, relaxed, over = canonicalize.decide_unified("i1", "void", 1, False)
    assert unified == "i1"
    assert relaxed is None
    assert over is True


def test_apply_gt_wrapper_ptr_to_void() -> None:
    text = "define ptr @cache_stat_init(ptr %0) {\n  ret ptr %0\n}\n"
    sig = {"ret": "ptr", "param_types": ["ptr"], "cc": None, "vararg": False}
    out = canonicalize.apply_gt_wrapper(text, "cache_stat_init", "void", sig)
    assert "define ptr @cache_stat_init_orig(ptr %0)" in out
    assert "define void @cache_stat_init(ptr %gt_arg0)" in out
    assert "call ptr @cache_stat_init_orig(ptr %gt_arg0)" in out
    assert "ret void" in out
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(out)[0]


# --- O0 alloca tracing + transitive callee widths -------------------------

_ALLOCA_BODY = [
    "define i32 @caller(ptr %p) {",
    "entry:",
    "  %slot = alloca i64, align 8",
    "  call void @llvm.lifetime.start.p0.i64(i64 8, ptr %slot)",
    "  %call = call i64 @target(ptr %p)",
    "  store i64 %call, ptr %slot, align 8",
    "  %v = load i64, ptr %slot, align 8",
    "  %t = trunc i64 %v to i32",
    "  ret i32 %t",
    "}",
]


def test_demanded_alloca_trunc_trace() -> None:
    masks = canonicalize.demanded_bits_in_function(
        list(_ALLOCA_BODY), {"%call": 64})
    assert canonicalize.mask_to_width(masks["%call"], 64) == 32


def test_demanded_alloca_escape_multiple_store_and_full_use() -> None:
    # Escaping slot (address passed to a call): full width kept.
    body = list(_ALLOCA_BODY)
    body.insert(5, "  call void @use(ptr %slot)")
    masks = canonicalize.demanded_bits_in_function(body, {"%call": 64})
    assert canonicalize.mask_to_width(masks["%call"], 64) == 64
    # Multiple stores to the slot: full width kept.
    body = list(_ALLOCA_BODY)
    body.insert(6, "  store i64 %call, ptr %slot, align 8")
    masks = canonicalize.demanded_bits_in_function(body, {"%call": 64})
    assert canonicalize.mask_to_width(masks["%call"], 64) == 64
    # A full-width consumer of the load (ret i64): full width kept.
    body = [
        "define i64 @caller(ptr %p) {",
        "  %slot = alloca i64, align 8",
        "  %call = call i64 @target(ptr %p)",
        "  store i64 %call, ptr %slot, align 8",
        "  %v = load i64, ptr %slot, align 8",
        "  ret i64 %v",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(body, {"%call": 64})
    assert canonicalize.mask_to_width(masks["%call"], 64) == 64


def test_demanded_transitive_callee_param_width() -> None:
    body = [
        "define void @strmode_like(i32 %m, ptr %p) {",
        "  %r = call i8 @ftypelet(i32 %m)",
        "  %a = and i32 %m, 256",
        "  %c = icmp ne i32 %a, 0",
        "  br i1 %c, label %x, label %y",
        "x:",
        "  ret void",
        "y:",
        "  ret void",
        "}",
    ]
    # Without the callee proof the call argument demands full width.
    masks = canonicalize.demanded_bits_in_function(body, {"%m": 32})
    assert masks["%m"].bit_length() == 32
    # ftypelet proven to demand only 16 bits: param narrows to 16.
    masks = canonicalize.demanded_bits_in_function(
        body, {"%m": 32}, callee_param_widths={"ftypelet": {0: 16}})
    assert masks["%m"].bit_length() == 16


def test_demanded_vector_strmode_width_16_positive() -> None:
    assert canonicalize.ssa_width_from_def(
        "and <12 x i32> %14, <i32 1, i32 512, i32 2>") == 32
    assert canonicalize.ssa_width_from_def(
        "insertelement <12 x i32> poison, i32 %0, i64 0") == 32
    assert canonicalize.ssa_width_from_def(
        "shufflevector <12 x i32> %13, <12 x i32> poison, "
        "<12 x i32> zeroinitializer") == 32
    assert canonicalize.ssa_width_from_def(
        "extractelement <12 x i1> %24, i64 11") == 1
    assert canonicalize.ssa_width_from_def(
        "trunc <4 x i32> %x to <4 x i8>") == 8
    assert canonicalize.ssa_width_from_def(
        "select <4 x i1> %c, <4 x i32> %a, <4 x i32> %b") == 32
    assert canonicalize.ssa_width_from_def(
        "and <vscale x 4 x i32> %x, splat (i32 1)") is None
    body = [
        "define void @strmode_like(i32 %m, ptr %p) {",
        "  %hi = and i32 %m, 61440",
        "  %adj = add nsw i32 %hi, -4096",
        "  %cmp = icmp ult i32 %adj, 49152",
        "  br i1 %cmp, label %t, label %f",
        "t:",
        "  %slice = lshr exact i32 %adj, 12",
        "  br label %f",
        "f:",
        "  %v0 = insertelement <12 x i32> poison, i32 %m, i64 0",
        "  %v1 = shufflevector <12 x i32> %v0, <12 x i32> poison, "
        "<12 x i32> zeroinitializer",
        "  %v2 = and <12 x i32> %v1, <i32 1, i32 512, i32 2, i32 4, "
        "i32 8, i32 1024, i32 16, i32 32, i32 64, i32 2048, i32 128, "
        "i32 256>",
        "  %vc = icmp eq <12 x i32> %v2, zeroinitializer",
        "  %b11 = extractelement <12 x i1> %vc, i64 11",
        "  %r = select i1 %b11, i8 45, i8 114",
        "  store i8 %r, ptr %p",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(body, {"%m": 32})
    assert masks["%m"] == 0xFFFF, hex(masks["%m"])
    assert canonicalize.mask_to_width(masks["%m"], 32) == 16
    # Also exercise LLVM's ``splat (iW c)`` vector constant form.
    splat_body = [
        "define void @f(i32 %m, ptr %p) {",
        "  %v0 = insertelement <4 x i32> poison, i32 %m, i64 0",
        "  %v1 = shufflevector <4 x i32> %v0, <4 x i32> poison, "
        "<4 x i32> zeroinitializer",
        "  %v2 = and <4 x i32> %v1, splat (i32 255)",
        "  %c = icmp eq <4 x i32> %v2, zeroinitializer",
        "  %e = extractelement <4 x i1> %c, i64 0",
        "  %r = select i1 %e, i8 1, i8 2",
        "  store i8 %r, ptr %p",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(splat_body, {"%m": 32})
    assert masks["%m"] == 0xFF, hex(masks["%m"])


def test_demanded_vector_const_negative_high_bit_and_unknown_lanes() -> None:
    def _vec_demand(const_expr):
        body = [
            "define void @f(i32 %m, ptr %p) {",
            "  %v0 = insertelement <4 x i32> poison, i32 %m, i64 0",
            "  %v1 = shufflevector <4 x i32> %v0, <4 x i32> poison, "
            "<4 x i32> zeroinitializer",
            f"  %v2 = and <4 x i32> %v1, {const_expr}",
            "  %c = icmp eq <4 x i32> %v2, zeroinitializer",
            "  %e = extractelement <4 x i1> %c, i64 0",
            "  %r = select i1 %e, i8 1, i8 2",
            "  store i8 %r, ptr %p",
            "  ret void",
            "}",
        ]
        masks = canonicalize.demanded_bits_in_function(body, {"%m": 32})
        return masks["%m"]

    # (a) A lane carrying a high bit (>= bit 16) must not narrow to 16.
    for const_expr in (
            "<i32 0x10000, i32 0, i32 0, i32 0>",
            "<i32 65536, i32 1, i32 2, i32 4>",
            "splat (i32 65536)"):
        mask = _vec_demand(const_expr)
        width = canonicalize.mask_to_width(mask, 32)
        assert 17 <= width <= 32, (const_expr, hex(mask), width)
        assert mask & 0x10000, (const_expr, hex(mask))
    # (b) Non-integer/unknown lanes fall back to the full 32-bit mask.
    for const_expr in (
            "<i32 1, i32 undef, i32 2, i32 4>",
            "<i32 1, i32 poison, i32 2, i32 4>",
            "<i32 1, i32 ptrtoint (ptr @g to i32), i32 2, i32 4>",
            "splat (i32 poison)"):
        mask = _vec_demand(const_expr)
        assert canonicalize.mask_to_width(mask, 32) == 32, (
            const_expr, hex(mask))
        assert mask == (1 << 32) - 1, (const_expr, hex(mask))


def test_demanded_extractelement_unknown_index_and_unknown_width() -> None:
    body = [
        "define void @f(i32 %m, i32 %idx, ptr %p) {",
        "  %v0 = insertelement <4 x i32> poison, i32 %m, i32 0",
        "  %e = extractelement <4 x i32> %v0, i32 %idx",
        "  %t = trunc i32 %e to i8",
        "  store i8 %t, ptr %p",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body, {"%m": 32, "%idx": 32})
    # Unknown index: conservatively keep the full element width 32 on
    # the vector and the full index width 32 on the index operand.
    assert masks["%m"] == (1 << 32) - 1, hex(masks["%m"])
    assert masks["%idx"] == (1 << 32) - 1, hex(masks["%idx"])
    # Constant index still allows the narrow dres (low 8 bits).
    body_const = [
        "define void @f(i32 %m, ptr %p) {",
        "  %v0 = insertelement <4 x i32> poison, i32 %m, i64 0",
        "  %e = extractelement <4 x i32> %v0, i64 0",
        "  %t = trunc i32 %e to i8",
        "  store i8 %t, ptr %p",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body_const, {"%m": 32})
    assert masks["%m"] == 0xFF, hex(masks["%m"])
    # (c) Non-vector unknown width stays on the conservative 64-bit path.
    ptr_body = [
        "define ptr @f(ptr %p) {",
        "  %r = call ptr @target(ptr %p)",
        "  ret ptr %r",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(ptr_body, {"%r": None})
    assert masks["%r"] == (1 << 64) - 1
    # Scalable vectors remain conservatively unknown-width (64-bit).
    scalable_body = [
        "define void @f(<vscale x 4 x i32> %m, ptr %p) {",
        "  %a = and <vscale x 4 x i32> %m, splat (i32 1)",
        "  %c = icmp eq <vscale x 4 x i32> %a, zeroinitializer",
        "  %e = extractelement <vscale x 4 x i1> %c, i32 0",
        "  %r = select i1 %e, i8 1, i8 2",
        "  store i8 %r, ptr %p",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        scalable_body, {"%m": None})
    assert masks["%m"] == (1 << 64) - 1, hex(masks["%m"])


def test_demanded_select_condition_mask_one_b1() -> None:
    # Review counterexample: a select whose value-width result demand
    # (bit 2, mask 4) must not leak into the i1 condition as mask 4.
    # The condition only observes bit 0; leaking 4 into the vector
    # ``and <4 x i1>`` constant masks it to 4 & 1 == 0 and wrongly
    # kills the entire condition chain including ``%x`` bit 1.
    body = [
        "define void @f(i32 %x, <4 x i32> %va, ptr %p) {",
        "  %xb = and i32 %x, 2",
        "  %cbit = icmp eq i32 %xb, 0",
        "  %v0 = insertelement <4 x i1> poison, i1 %cbit, i64 0",
        "  %cv = shufflevector <4 x i1> %v0, <4 x i1> poison, "
        "<4 x i1> zeroinitializer",
        "  %cond = and <4 x i1> %cv, "
        "<i1 true, i1 true, i1 true, i1 true>",
        "  %s = select <4 x i1> %cond, <4 x i32> %va, "
        "<4 x i32> zeroinitializer",
        "  %m = and <4 x i32> %s, <i32 4, i32 0, i32 0, i32 0>",
        "  store <4 x i32> %m, ptr %p",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body, {"%x": 32, "%va": 32})
    assert masks["%x"] & 2, hex(masks["%x"])
    assert canonicalize.mask_to_width(masks["%x"], 32) >= 2
    # The true arm receives the value-width demand (bit 2 = mask 4).
    assert masks["%va"] == 4, hex(masks["%va"])


def test_demanded_vector_and_metadata_and_const_b2() -> None:
    def _vec_and_demand(const_expr, meta=""):
        body = [
            "define void @f(i32 %m, ptr %p) {",
            "  %v0 = insertelement <4 x i32> poison, i32 %m, i64 0",
            "  %v1 = shufflevector <4 x i32> %v0, <4 x i32> poison, "
            "<4 x i32> zeroinitializer",
            f"  %v2 = and <4 x i32> %v1, {const_expr}{meta}",
            "  store <4 x i32> %v2, ptr %p",
            "  ret void",
            "}",
        ]
        masks = canonicalize.demanded_bits_in_function(body, {"%m": 32})
        return masks["%m"]

    # LLVM legal metadata name chars (``-``, ``$``, ``.``) must be
    # stripped before splitting the vector ``and`` operands.
    assert _vec_and_demand(
        "<i32 0, i32 255, i32 256, i32 0>", ", !foo-bar !0") == 0x1FF
    assert _vec_and_demand(
        "<i32 0, i32 255, i32 256, i32 0>", ", !a$b.c-d !7") == 0x1FF
    # Even when metadata/operand parsing cannot be stripped cleanly and
    # _split_typed_binary_operands fails, a vector ``and`` must fall
    # back to the conservative full demand and never match the scalar
    # regex (which would see lane ``i32 255,`` and yield 0xff).
    assert _vec_and_demand(
        "<i32 0, i32 255, i32 256, i32 0>", ", !{!0}") == (1 << 32) - 1
    # Negative lane constants and splat forms keep their high bits.
    assert _vec_and_demand("<i32 -1, i32 0, i32 0, i32 0>") == 0xFFFFFFFF
    assert _vec_and_demand("<i32 -65536, i32 0, i32 0, i32 0>") == 0xFFFF0000
    assert _vec_and_demand("splat (i32 -65536)") == 0xFFFF0000
    # ``and`` with zeroinitializer masks everything away.
    assert _vec_and_demand("zeroinitializer") == 0


def test_analyze_demanded_alloca_end_to_end() -> None:
    # End-to-end through a real .bc when llvm-as is available: an
    # O0 alloca-spilled trunc caller demands 32 (the alloca tracing
    # in demanded_bits_in_function), and adding a full-width caller
    # keeps the aggregate demanded width at 64.
    llvm_as = os.path.join(canonicalize.LLVM_BIN_DIR, "llvm-as")
    if not os.path.exists(llvm_as):
        return
    trunc_only = """
declare i64 @targetfn(ptr)
define i32 @caller_trunc(ptr %p) {
  %slot = alloca i64, align 8
  %call = call i64 @targetfn(ptr %p)
  store i64 %call, ptr %slot, align 8
  %v = load i64, ptr %slot, align 8
  %t = trunc i64 %v to i32
  ret i32 %t
}
"""
    with_full = trunc_only + """
define i64 @caller_full(ptr %p) {
  %call = call i64 @targetfn(ptr %p)
  ret i64 %call
}
"""
    with tempfile.TemporaryDirectory() as td:
        paths = {}
        for tag, text in (("trunc", trunc_only), ("full", with_full)):
            ll_path = os.path.join(td, tag + ".ll")
            bc_path = os.path.join(td, tag + ".bc")
            with open(ll_path, "w") as fh:
                fh.write(text)
            r = subprocess.run([llvm_as, ll_path, "-o", bc_path],
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            paths[tag] = bc_path
        info = canonicalize.analyze_demanded(
            {"targetfn": "i64"}, [paths["trunc"]])
        assert info["targetfn"]["demanded_width"] == 32
        assert info["targetfn"]["n_direct_calls"] == 1
        info = canonicalize.analyze_demanded(
            {"targetfn": "i64"}, [paths["full"]])
        assert info["targetfn"]["demanded_width"] == 64
        assert info["targetfn"]["n_direct_calls"] == 2


def _assemble_bcs(td, texts):
    llvm_as = os.path.join(canonicalize.LLVM_BIN_DIR, "llvm-as")
    if not os.path.exists(llvm_as):
        return None
    paths = {}
    for tag, text in texts.items():
        ll_path = os.path.join(td, tag + ".ll")
        bc_path = os.path.join(td, tag + ".bc")
        with open(ll_path, "w") as fh:
            fh.write(text)
        r = subprocess.run([llvm_as, ll_path, "-o", bc_path],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        paths[tag] = bc_path
    return paths


def test_demanded_bits_ret_demand_mask() -> None:
    ret_only = [
        "define i64 @caller(ptr %p) {",
        "  %r = call i64 @target(ptr %p)",
        "  ret i64 %r",
        "}",
    ]
    # ret_demand_mask=0: the return is unobserved, so no demand at all.
    masks = canonicalize.demanded_bits_in_function(
        ret_only, {"%r": 64}, ret_demand_mask=0)
    assert masks["%r"] == 0
    # Positive ret mask injects only those bits.
    masks = canonicalize.demanded_bits_in_function(
        ret_only, {"%r": 64}, ret_demand_mask=0xFF)
    assert masks["%r"] == 0xFF
    # Non-ret direct sinks still inject full demand with ret mask 0.
    body = [
        "define void @caller(ptr %p, ptr %out) {",
        "  %r = call i64 @target(ptr %p)",
        "  store i64 %r, ptr %out",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body, {"%r": 64}, ret_demand_mask=0)
    assert canonicalize.mask_to_width(masks["%r"], 64) == 64
    # A multi-store non-escaping local alloca in the transitive model
    # routes demand through its load(s), not through the store itself:
    # ret_demand_mask=0 leaves the target unobserved, while a demanded
    # return propagates all the way back; default mode stays conservative.
    alloca_body = [
        "define i64 @caller(ptr %p) {",
        "  %slot = alloca i64, align 8",
        "  %r = call i64 @target(ptr %p)",
        "  %a = add i64 %r, 1",
        "  store i64 %a, ptr %slot",
        "  store i64 %a, ptr %slot",
        "  %v = load i64, ptr %slot",
        "  ret i64 %v",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        alloca_body, {"%r": 64}, ret_demand_mask=0)
    assert masks["%r"] == 0
    masks = canonicalize.demanded_bits_in_function(
        alloca_body, {"%r": 64}, ret_demand_mask=(1 << 64) - 1)
    assert masks["%r"] == (1 << 64) - 1
    masks = canonicalize.demanded_bits_in_function(
        alloca_body, {"%r": 64})
    assert canonicalize.mask_to_width(masks["%r"], 64) == 64
    # If the slot escapes, its stores remain direct full-width sinks.
    escaped = list(alloca_body)
    escaped.insert(5, "  call void @use(ptr %slot)")
    masks = canonicalize.demanded_bits_in_function(
        escaped, {"%r": 64}, ret_demand_mask=0)
    assert canonicalize.mask_to_width(masks["%r"], 64) == 64


def test_analyze_demanded_linked_filter_positive_negative() -> None:
    texts = {
        # Linked TU: human_time ignores nstrftime's return value.
        "strftime_linked": """
define i64 @nstrftime(ptr %p) {
  ret i64 7
}
define void @human_time(ptr %p) {
  %r = call i64 @nstrftime(ptr %p)
  ret void
}
""",
        # Unlinked archive TU: debug_strfdatetime observes nstrftime's
        # low 32 bits.
        "strftime_unlinked": """
declare i64 @nstrftime(ptr)
define void @debug_strfdatetime(ptr %p, ptr %out) {
  %r = call i64 @nstrftime(ptr %p)
  %t = trunc i64 %r to i32
  store i32 %t, ptr %out
  ret void
}
""",
        # Unlinked archive TU with only a global table taking the address.
        "strftime_table_unlinked": """
declare i64 @nstrftime(ptr)
@unlinked_strftime_table = global ptr @nstrftime
""",
        # Linked TU: utimecmpat observes only the low 32 bits.
        "atime_linked": """
define i64 @get_stat_atime_ns(ptr %p) {
  ret i64 9
}
define void @utimecmpat(ptr %p, ptr %out) {
  %r = call i64 @get_stat_atime_ns(ptr %p)
  %t = trunc i64 %r to i32
  store i32 %t, ptr %out
  ret void
}
""",
        # Unlinked archive TU: utimens compares the full 64 bits.
        "atime_unlinked": """
declare i64 @get_stat_atime_ns(ptr)
define void @utimens(ptr %p) {
  %r = call i64 @get_stat_atime_ns(ptr %p)
  %c = icmp eq i64 %r, 0
  br i1 %c, label %x, label %y
x:
  ret void
y:
  ret void
}
""",
    }
    targets = {"nstrftime": "i64", "get_stat_atime_ns": "i64"}
    linked = {"nstrftime", "human_time",
              "get_stat_atime_ns", "utimecmpat"}
    with tempfile.TemporaryDirectory() as td:
        paths = _assemble_bcs(td, texts)
        if paths is None:
            return
        all_bcs = list(paths.values())
        # Positive 1: unlinked observers/address-taken tables are
        # filtered out; linked callers give 0 and 32 respectively.
        for transitive in (True, False):
            info = canonicalize.analyze_demanded(
                targets, all_bcs, linked_funcs=linked,
                transitive_ret=transitive)
            assert info["nstrftime"]["demanded_width"] == 0, info
            assert info["nstrftime"]["n_direct_calls"] == 1
            assert info["nstrftime"]["address_taken"] is False
            assert info["get_stat_atime_ns"]["demanded_width"] == 32, info
            assert info["get_stat_atime_ns"]["n_direct_calls"] == 1
            assert info["nstrftime"]["filtered_unlinked_defines"] == 2
            assert info["nstrftime"]["filtered_unlinked_call_sites"] == 1
            assert info["get_stat_atime_ns"]["filtered_unlinked_call_sites"] == 1
            assert info["nstrftime"]["transitive_ret"] is transitive
            assert info["nstrftime"]["transitive_dead_callers"] == (
                1 if transitive else 0)
        # Negative 1: a caller that is really linked keeps its 32/64
        # observation (never silently relaxed).
        info = canonicalize.analyze_demanded(
            targets, all_bcs,
            linked_funcs=linked | {"utimens"}, transitive_ret=True)
        assert info["get_stat_atime_ns"]["demanded_width"] == 64, info
        assert info["get_stat_atime_ns"]["n_direct_calls"] == 2
        assert info["get_stat_atime_ns"]["filtered_unlinked_call_sites"] == 0
        assert info["nstrftime"]["filtered_unlinked_defines"] == 1
        info = canonicalize.analyze_demanded(
            targets, all_bcs,
            linked_funcs=linked | {"debug_strfdatetime"},
            transitive_ret=True)
        assert info["nstrftime"]["demanded_width"] == 32, info
        assert info["nstrftime"]["n_direct_calls"] == 2
        assert info["nstrftime"]["filtered_unlinked_call_sites"] == 0
        assert info["get_stat_atime_ns"]["filtered_unlinked_call_sites"] == 1
        # Negative 2: linked_funcs=None falls back to the conservative
        # full scan (unlinked callers and address table count).
        info = canonicalize.analyze_demanded(
            targets, all_bcs, linked_funcs=None, transitive_ret=False)
        assert info["nstrftime"]["demanded_width"] == 64, info
        assert info["nstrftime"]["address_taken"] is True
        assert info["get_stat_atime_ns"]["demanded_width"] == 64, info
        assert info["nstrftime"]["filtered_unlinked_defines"] == 0
        assert info["nstrftime"]["filtered_unlinked_call_sites"] == 0
        info = canonicalize.analyze_demanded(
            targets, all_bcs, linked_funcs=None, transitive_ret=True)
        assert info["nstrftime"]["demanded_width"] == 64, info
        assert info["nstrftime"]["address_taken"] is True
        assert info["get_stat_atime_ns"]["demanded_width"] == 64, info
        assert info["nstrftime"]["filtered_unlinked_defines"] == 0
        assert info["nstrftime"]["filtered_unlinked_call_sites"] == 0


_TRANSITIVE_CALLER_ROOT = """
define i64 @C(i64 %x) {
  %r = add i64 %x, 1
  ret i64 %r
}
"""


def _run_transitive_child(td, b_text, extra="", linked=None,
                          exported=None, main_text=None):
    texts = {
        "child": _TRANSITIVE_CALLER_ROOT + b_text + extra,
        "root": main_text or """
declare i64 @B(ptr)
define void @main(ptr %p) {
  %r = call i64 @B(ptr %p)
  ret void
}
""",
    }
    paths = _assemble_bcs(td, texts)
    if paths is None:
        return None
    if linked is None:
        linked = {"main", "B", "C"}
    return canonicalize.analyze_demanded(
        {"C": "i64"}, list(paths.values()),
        exported_names=exported, linked_funcs=linked, transitive_ret=True)


def test_analyze_demanded_transitive_dead_return() -> None:
    # Positive 2: main ignores B's return; B accumulates C's return and
    # returns it with no other side effect => C is never observed.
    b_text = """
define i64 @B(ptr %p) {
  %a = call i64 @C(i64 1)
  %b = add i64 %a, 2
  ret i64 %b
}
"""
    with tempfile.TemporaryDirectory() as td:
        paths = _assemble_bcs(td, {
            "child": _TRANSITIVE_CALLER_ROOT + b_text,
            "root": """
declare i64 @B(ptr)
define void @main(ptr %p) {
  %r = call i64 @B(ptr %p)
  ret void
}
""",
        })
        if paths is None:
            return
        local = canonicalize.analyze_demanded(
            {"C": "i64"}, list(paths.values()),
            linked_funcs={"main", "B", "C"}, transitive_ret=False)
        assert local["C"]["demanded_width"] == 64, local
        dead = canonicalize.analyze_demanded(
            {"C": "i64"}, list(paths.values()),
            linked_funcs={"main", "B", "C"}, transitive_ret=True)
        assert dead["C"]["demanded_width"] == 0, dead
        assert dead["C"]["demanded_ret"] == "void"
        assert dead["C"]["transitive_ret"] is True
        assert dead["C"]["transitive_dead_callers"] == 1

        # Sanity: if main returns B's result, the chain stays demanded.
        paths_live = _assemble_bcs(td, {
            "child": _TRANSITIVE_CALLER_ROOT + b_text,
            "root": """
declare i64 @B(ptr)
define i64 @main(ptr %p) {
  %r = call i64 @B(ptr %p)
  ret i64 %r
}
""",
        })
        live = canonicalize.analyze_demanded(
            {"C": "i64"}, list(paths_live.values()),
            linked_funcs={"main", "B", "C"}, transitive_ret=True)
        assert live["C"]["demanded_width"] == 64, live


def test_analyze_demanded_transitive_negative_observable_sinks() -> None:
    # Negative 3: B has a direct observable sink for C's result (store,
    # branch, or external call) even though main ignores B's return.
    b_store = """
define i64 @B(ptr %p) {
  %a = call i64 @C(i64 1)
  store i64 %a, ptr %p
  ret i64 0
}
"""
    b_branch = """
define i64 @B(ptr %p) {
  %a = call i64 @C(i64 1)
  %c = icmp eq i64 %a, 0
  br i1 %c, label %x, label %y
x:
  ret i64 0
y:
  ret i64 1
}
"""
    b_external = """
declare void @external_sink(i64)
define i64 @B(ptr %p) {
  %a = call i64 @C(i64 1)
  call void @external_sink(i64 %a)
  ret i64 0
}
"""
    with tempfile.TemporaryDirectory() as td:
        for b_text in (b_store, b_branch, b_external):
            info = _run_transitive_child(td, b_text)
            if info is None:
                return
            assert info["C"]["demanded_width"] == 64, info


def test_analyze_demanded_transitive_negative_exported_or_addrtaken_b() -> None:
    # Negative 4: B is exported or address-taken, so B's return is
    # observable from outside even when main ignores it.
    b_text = """
define i64 @B(ptr %p) {
  %a = call i64 @C(i64 1)
  %b = add i64 %a, 2
  ret i64 %b
}
"""
    with tempfile.TemporaryDirectory() as td:
        info = _run_transitive_child(
            td, b_text, exported={"B"})
        if info is None:
            return
        assert info["C"]["demanded_width"] == 64, info

        # Address-taken through a linked global table (module-level line).
        extra = "@fp_table = global ptr @B\n"
        info = _run_transitive_child(
            td, b_text, extra=extra, linked={"main", "B", "C"})
        assert info["C"]["demanded_width"] == 64, info


# --- GT-verified narrowed-param width projection --------------------------

_WIDTH_GT = """
declare void @foo(i32, ptr)
define void @bar(i32 %m, ptr %p) {
  call void @foo(i32 %m, ptr %p)
  ret void
}
"""

_WIDTH_LI_ZEXT = """
declare void @foo(i32, ptr)
define void @bar(i16 %m, ptr %p) {
  %z = zext i16 %m to i32
  call void @foo(i32 %z, ptr %p)
  ret void
}
"""


def test_fix2_width_projection_zext_and_mask() -> None:
    g2, l2, s = canonicalize.apply_fix2_width(
        _WIDTH_GT, _WIDTH_LI_ZEXT, "bar", {"foo": {0: 16}})
    assert "declare void @foo(i16, ptr)" in g2
    assert "declare void @foo(i16, ptr)" in l2
    assert s.get("fix2w_proj_foo") == 1
    assert re.search(r"%_v2btrunc\d+ = trunc i32 %m to i16", g2)
    assert re.search(r"%_v2btrunc\d+ = trunc i32 %z to i16", l2)
    assert "call void @foo(i16 %_v2btrunc" in g2
    assert "call void @foo(i16 %_v2btrunc" in l2
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(g2)[0]
        assert canonicalize.verify_text(l2)[0]

    # `and`-masked lifted argument is likewise narrowed evidence,
    # and apply_fix2 (with the widths map) performs the projection.
    li_and = """
declare void @foo(i32, ptr)
define void @bar(i32 %m, ptr %p) {
  %z = and i32 %m, 65535
  call void @foo(i32 %z, ptr %p)
  ret void
}
"""
    g3, l3, s3 = canonicalize.apply_fix2(
        _WIDTH_GT, li_and, "bar", {}, demanded_param_widths={"foo": {0: 16}})
    assert "declare void @foo(i16, ptr)" in g3
    assert "declare void @foo(i16, ptr)" in l3
    assert s3.get("fix2w_proj_foo") == 1
    # Without the map, apply_fix2 alone must not project widths.
    _g4, _l4, s4 = canonicalize.apply_fix2(_WIDTH_GT, li_and, "bar", {})
    assert not s4.get("fix2w_params_projected")


def test_fix2_width_negative_cases() -> None:
    # Demanded width == type width: no projection.
    g, l, s = canonicalize.apply_fix2_width(
        _WIDTH_GT, _WIDTH_LI_ZEXT, "bar", {"foo": {0: 32}})
    assert g == _WIDTH_GT and l == _WIDTH_LI_ZEXT and not s
    # Lifted argument not narrowed/masked: no projection.
    li_plain = """
declare void @foo(i32, ptr)
define void @bar(i32 %m, ptr %p) {
  call void @foo(i32 %m, ptr %p)
  ret void
}
"""
    g, l, s = canonicalize.apply_fix2_width(
        _WIDTH_GT, li_plain, "bar", {"foo": {0: 16}})
    assert g == _WIDTH_GT and l == li_plain and not s
    # Mask wider than the proven width (65536 needs 17 bits): no.
    li_wide = li_plain.replace(
        "  call void @foo(i32 %m, ptr %p)",
        "  %z = and i32 %m, 65536\n  call void @foo(i32 %z, ptr %p)")
    g, l, s = canonicalize.apply_fix2_width(
        _WIDTH_GT, li_wide, "bar", {"foo": {0: 16}})
    assert g == _WIDTH_GT and l == li_wide and not s
    # Callee defined (not merely declared) in the GT module: no.
    gt_def = _WIDTH_GT.replace(
        "declare void @foo(i32, ptr)",
        "define void @foo(i32 %x, ptr %p) {\n  ret void\n}")
    g, l, s = canonicalize.apply_fix2_width(
        gt_def, _WIDTH_LI_ZEXT, "bar", {"foo": {0: 16}})
    assert g == gt_def and l == _WIDTH_LI_ZEXT and not s
    # Callee absent from the widths map (pure external): no.
    g, l, s = canonicalize.apply_fix2_width(
        _WIDTH_GT, _WIDTH_LI_ZEXT, "bar", {"other": {0: 16}})
    assert g == _WIDTH_GT and l == _WIDTH_LI_ZEXT and not s


def test_fix2_width_small_demanded_width_projection() -> None:
    # ``gnu_mbswidth`` shape: GT ``mbsnwidth(ptr, i64, i32)`` only
    # observes the low 2 flag bits (``flags & 3``), while the lifted
    # caller passes a value extended from 8 bits.  Both calls must be
    # narrowed to i2 so Alive2 can equate the opaque-callee arguments.
    gt = """
declare i32 @mbsnwidth(ptr, i64, i32)
define i32 @gnu(ptr %s, i32 %flags) {
  %r = call i32 @mbsnwidth(ptr %s, i64 0, i32 %flags)
  ret i32 %r
}
"""
    li = """
declare i32 @mbsnwidth(ptr, i64, i32)
define i32 @gnu(ptr %s, i8 %narrow) {
  %z = zext i8 %narrow to i32
  %r = call i32 @mbsnwidth(ptr %s, i64 0, i32 %z)
  ret i32 %r
}
"""
    g2, l2, s = canonicalize.apply_fix2_width(
        gt, li, "gnu", {"mbsnwidth": {2: 2}})
    assert s.get("fix2w_proj_mbsnwidth") == 1
    assert "declare i32 @mbsnwidth(ptr, i64, i2)" in g2
    assert "declare i32 @mbsnwidth(ptr, i64, i2)" in l2
    assert re.search(r"%_v2btrunc\d+ = trunc i32 %flags to i2", g2), g2
    assert re.search(r"%_v2btrunc\d+ = trunc i32 %z to i2", l2), l2
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(g2)[0], g2
        assert canonicalize.verify_text(l2)[0], l2

    # No tgt-side narrowing evidence: a plain full-width argument is
    # never truncated to the small demanded width.
    li_plain = """
declare i32 @mbsnwidth(ptr, i64, i32)
define i32 @gnu(ptr %s, i32 %flags) {
  %r = call i32 @mbsnwidth(ptr %s, i64 0, i32 %flags)
  ret i32 %r
}
"""
    g, l, s = canonicalize.apply_fix2_width(
        gt, li_plain, "gnu", {"mbsnwidth": {2: 2}})
    assert g == gt and l == li_plain and not s
    # Demanded width == declared width: nothing to project.
    g, l, s = canonicalize.apply_fix2_width(
        gt, li, "gnu", {"mbsnwidth": {2: 32}})
    assert g == gt and l == li and not s


def test_merge_demanded_param_width_entries() -> None:
    # A definition demanding full width vetoes the narrowing.
    merged = canonicalize._merge_demanded_param_width_entries([
        {"foo": {"param_types": ["i32", "ptr"], "widths": {0: 16}}},
        {"foo": {"param_types": ["i32", "ptr"], "widths": {0: 32}}},
    ])
    assert merged == {}
    # Otherwise the maximum over definitions wins.
    merged = canonicalize._merge_demanded_param_width_entries([
        {"foo": {"param_types": ["i32", "ptr"], "widths": {0: 16}}},
        {"foo": {"param_types": ["i32", "ptr"], "widths": {0: 12}}},
    ])
    assert merged == {"foo": {0: 16}}
    # Type disagreement across definitions vetoes the index.
    merged = canonicalize._merge_demanded_param_width_entries([
        {"foo": {"param_types": ["i32"], "widths": {0: 16}}},
        {"foo": {"param_types": ["i64"], "widths": {0: 16}}},
    ])
    assert merged == {}


# --- RELRO GOT external-function-pointer folding --------------------------

_RELRO_GT = """
declare i32 @strcmp(ptr, ptr)
declare i32 @cmp_name(ptr, ptr, ptr)
define i32 @strcmp_name(ptr %a, ptr %b) {
  %r = call i32 @cmp_name(ptr %a, ptr %b, ptr @strcmp)
  ret i32 %r
}
"""

_RELRO_LI = """
declare i32 @cmp_name(ptr, ptr, ptr)
define i32 @strcmp_name(ptr %a, ptr %b) {
  %p = load i64, ptr inttoptr (i64 163744 to ptr), align 1
  %q = inttoptr i64 %p to ptr
  %r = call i32 @cmp_name(ptr %a, ptr %b, ptr %q)
  ret i32 %r
}
"""


def test_relro_got_function_load_fold_positive_and_negative() -> None:
    out, stats = canonicalize.fold_relro_got_function_loads(
        _RELRO_LI, _RELRO_GT, {163744: "strcmp"})
    assert stats.get("relro_got_fnptr_folded") == 1
    assert stats.get("relro_got_fnptr_decls_added") == 1
    assert "%p = ptrtoint ptr @strcmp to i64" in out
    assert "declare i32 @strcmp(ptr, ptr)" in out
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(out)[0], out

    # A writable/non-RELRO slot simply is not in the map.
    out2, stats2 = canonicalize.fold_relro_got_function_loads(
        _RELRO_LI, _RELRO_GT, {163752: "strcmp"})
    assert "%p = load i64, ptr inttoptr (i64 163744 to ptr)" in out2
    assert "ptrtoint ptr @strcmp" not in out2
    assert not stats2.get("relro_got_fnptr_folded")

    # A GOT data object has no function declaration in the GT module:
    # folding it would invent a function symbol, so nothing changes.
    gt_data = "@stdout = external global i64\n" + _RELRO_GT.replace(
        "declare i32 @strcmp(ptr, ptr)\n", "")
    out3, stats3 = canonicalize.fold_relro_got_function_loads(
        _RELRO_LI, gt_data, {163744: "strcmp"})
    assert "%p = load i64, ptr inttoptr (i64 163744 to ptr)" in out3
    assert "ptrtoint ptr @strcmp" not in out3
    assert not stats3.get("relro_got_fnptr_folded")

    # A pointer-typed lifted load (already ptr-lifted) is folded too.
    li_ptr = _RELRO_LI.replace(
        "  %p = load i64, ptr inttoptr (i64 163744 to ptr), align 1\n"
        "  %q = inttoptr i64 %p to ptr\n",
        "  %q = load ptr, ptr inttoptr (i64 163744 to ptr), align 1\n")
    out4, stats4 = canonicalize.fold_relro_got_function_loads(
        li_ptr, _RELRO_GT, {163744: "strcmp"})
    assert stats4.get("relro_got_fnptr_folded") == 1
    assert "getelementptr i8, ptr @strcmp, i64 0" in out4
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(out4)[0], out4


# --- constant read-only fnptr global load folding --------------------------

def test_const_fnptr_global_load_fold_positive_and_v2c_align() -> None:
    # Positive: internal/private/implicit-default (hidden) read-only
    # ``constant ptr @memset`` globals fold loads into direct calls on
    # BOTH sides.
    global_lines = (
        "@G = internal constant ptr @memset, align 8",
        "@G = private constant ptr @memset, align 8",
        "@G = hidden constant ptr @memset, align 8",
    )
    for global_line in global_lines:
        gt = f"""
{global_line}
declare ptr @memset(ptr, i32, i64)
define void @secure_zero_memory(ptr %dst, i64 %len) {{
  %3 = load ptr, ptr @G, align 8
  %4 = call ptr %3(ptr %dst, i32 0, i64 %len)
  ret void
}}
"""
        li = f"""
{global_line}
declare ptr @memset(ptr, i32, i64)
define void @secure_zero_memory(ptr %dst, i64 %len) {{
  %5 = load ptr, ptr @G, align 8
  %6 = call ptr %5(ptr %dst, i32 0, i64 %len)
  ret void
}}
"""
        gt_fold, gt_st = canonicalize.fold_constant_fnptr_global_loads(gt)
        li_fold, li_st = canonicalize.fold_constant_fnptr_global_loads(li)
        assert gt_st.get("const_fnptr_loads_folded") == 1, gt_st
        assert li_st.get("const_fnptr_loads_folded") == 1, li_st
        assert "load ptr, ptr @G" not in gt_fold
        assert "load ptr, ptr @G" not in li_fold
        assert "call ptr %3" not in gt_fold
        assert "call ptr %5" not in li_fold
        assert "call ptr @memset(ptr %dst, i32 0, i64 %len)" in gt_fold, gt_fold
        assert "call ptr @memset(ptr %dst, i32 0, i64 %len)" in li_fold, li_fold
        if os.path.exists(canonicalize.OPT):
            assert canonicalize.verify_text(gt_fold)[0], gt_fold
            assert canonicalize.verify_text(li_fold)[0], li_fold

    # After the GT fold, v2c sees the libc ``memset`` call directly and
    # aligns it to the lifted side's ``llvm.memset.p0.i64`` intrinsic.
    li_intr = """
declare void @llvm.memset.p0.i64(ptr, i8, i64, i1)
define void @secure_zero_memory(ptr %dst, i64 %len) {
  call void @llvm.memset.p0.i64(ptr align 1 %dst, i8 0, i64 %len, i1 false)
  ret void
}
"""
    gt_libc, gt_intr = canonicalize.called_families(gt_fold)
    li_libc, li_intr_fams = canonicalize.called_families(li_intr)
    assert gt_libc == {"memset"} and not gt_intr, (gt_libc, gt_intr)
    assert not li_libc and li_intr_fams == {"memset"}, (li_libc, li_intr_fams)
    gt_families = gt_libc & li_intr_fams
    assert gt_families == {"memset"}, gt_families
    gt2c, v2c_st = canonicalize.convert_side(gt_fold, gt_families)
    assert v2c_st.get("sites_memset") == 1, v2c_st
    assert re.search(
        r"call void @llvm\.memset\.p0\.i64\("
        r"ptr (?:align 1 )?%dst, i8 0, i64 %len, i1 false\)", gt2c), gt2c
    assert "call ptr @memset" not in gt2c
    # The folded global still references ``@memset``, so its declare
    # must be kept (removing it would leave invalid IR).
    assert "declare ptr @memset(ptr, i32, i64)" in gt2c, gt2c
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(gt2c)[0], gt2c


def test_const_fnptr_global_load_fold_negative_guards() -> None:
    def check_not_folded(global_defs, load_snippet="", *,
                         call_snippet=None, extra_after=""):
        if call_snippet is None:
            call_snippet = "  %4 = call ptr %3(ptr %dst, i32 0, i64 %len)"
        src = f"""
{global_defs}
declare ptr @memset(ptr, i32, i64)
define void @f(ptr %dst, i64 %len) {{
{load_snippet or "  %3 = load ptr, ptr @G, align 8"}
{call_snippet}
  ret void
}}
{extra_after}"""
        out, stats = canonicalize.fold_constant_fnptr_global_loads(src)
        assert out == src, (out, stats)
        assert not stats.get("const_fnptr_loads_folded"), stats
        return out, stats

    # Mutable global (``global`` keyword, not ``constant``).
    check_not_folded("@G = global ptr @memset, align 8")
    # Interposable linkage / preemption.
    check_not_folded("@G = weak constant ptr @memset, align 8")
    check_not_folded("@G = linkonce_odr constant ptr @memset, align 8")
    check_not_folded("@G = dso_preemptable constant ptr @memset, align 8")
    # Initializer is not a function symbol (data object).
    check_not_folded("@not_a_func = global i32 0\n"
                     "@G = internal constant ptr @not_a_func, align 8",
                     )
    # Atomic load.
    check_not_folded(
        "@G = internal constant ptr @memset, align 8",
        "  %3 = load atomic ptr, ptr @G seq_cst, align 8")
    # Offset GEP load (pointer operand is not exactly @G).
    check_not_folded(
        "@G = internal constant ptr @memset, align 8",
        "  %p = getelementptr inbounds i8, ptr @G, i64 8\n"
        "  %3 = load ptr, ptr %p, align 8")
    # Module-level write reference to @G disqualifies the global.
    check_not_folded(
        "@G = internal constant ptr @memset, align 8",
        extra_after="define void @writer() {\n"
                    "  store ptr @memset, ptr @G, align 8\n"
                    "  ret void\n"
                    "}\n")
    # thread_local / non-zero addrspace / non-ptr type are rejected too.
    check_not_folded(
        "@G = internal thread_local constant ptr @memset, align 8")
    check_not_folded(
        "@G = internal addrspace(1) constant ptr @memset, align 8")
    check_not_folded(
        "@G = internal constant i64 0, align 8",
        "  %3 = load i64, ptr @G, align 8",
        call_snippet="  %4 = add i64 %3, 1")


def test_const_fnptr_global_load_fold_ssa_token_boundary() -> None:
    # ``%3`` must never rewrite ``%30`` (or ``%31`` / ``%x3``).
    src = """
@G = internal constant ptr @memset, align 8
declare ptr @memset(ptr, i32, i64)
declare void @sink(i64)
define void @f(ptr %dst, i64 %len) {
  %3 = load ptr, ptr @G, align 8
  %30 = add i64 %len, 1
  %31 = add i64 %len, 2
  %x3 = add i64 %len, 3
  call void @sink(i64 %30)
  call void @sink(i64 %31)
  call void @sink(i64 %x3)
  %res = call ptr %3(ptr %dst, i32 0, i64 %30)
  ret void
}
"""
    out, stats = canonicalize.fold_constant_fnptr_global_loads(src)
    assert stats.get("const_fnptr_loads_folded") == 1, stats
    assert "load ptr, ptr @G" not in out
    assert "%res = call ptr @memset(ptr %dst, i32 0, i64 %30)" in out, out
    assert "%30 = add i64 %len, 1" in out, out
    assert "%31 = add i64 %len, 2" in out, out
    assert "%x3 = add i64 %len, 3" in out, out
    assert "@memset(i64 %30)" not in out
    assert "@memset(ptr %dst, i32 0, i64 @memset)" not in out
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(out)[0], out


# --- non-callee external function symbol declarations --------------------

_STRCMP_NAME_GT = """
declare i32 @strcmp(ptr, ptr)
declare i32 @cmp_name(ptr, ptr, ptr)
define i32 @strcmp_name(ptr %a, ptr %b) {
  %r = call i32 @cmp_name(ptr %a, ptr %b, ptr @strcmp)
  ret i32 %r
}
"""

_STRCMP_NAME_LIFTED_SIG = {
    "ret": "i64", "cc": None, "vararg": False,
    "params": [{"type": "i64", "name": "%RDI.arg", "attrs": ""},
               {"type": "i64", "name": "%RSI.arg", "attrs": ""}],
    "param_types": ["i64", "i64"],
}

_STRCMP_NAME_GT_SIG = {
    "ret": "i32", "cc": None, "vararg": False,
    "params": [{"type": "ptr", "name": "%a", "attrs": ""},
               {"type": "ptr", "name": "%b", "attrs": ""}],
    "param_types": ["ptr", "ptr"],
}


def test_non_callee_external_fnptr_ref_emits_gt_decl() -> None:
    body = [
        "entry:",
        "  %notdec_stack.native = alloca [24 x i8], align 16",
        "  call void @notdec.register.native_frame.keep(ptr nonnull %notdec_stack.native)",
        "  %0 = call i64 @FUN_c080(i64 %RDI.arg, i64 %RSI.arg, "
        "i64 ptrtoint (ptr @strcmp to i64))",
        "  ret i64 %0",
    ]
    fun_sig = canonicalize.parse_sig_line(
        "declare i64 @FUN_c080(i64, i64, i64)")
    strcmp_lifted_sig = canonicalize.parse_sig_line(
        "declare i64 @strcmp(i64, i64)")
    for with_lifted_strcmp in (True, False):
        ctx = make_ctx(_STRCMP_NAME_GT, gt_name="strcmp_name", level="A")
        ctx.cd.lifted_declares = {
            "FUN_c080": {"line": "declare i64 @FUN_c080(i64, i64, i64)",
                         "sig": fun_sig},
        }
        if with_lifted_strcmp:
            ctx.cd.lifted_declares["strcmp"] = {
                "line": "declare i64 @strcmp(i64, i64)",
                "sig": strcmp_lifted_sig,
            }
        text = ctx.build(
            _STRCMP_NAME_LIFTED_SIG, body, _STRCMP_NAME_GT_SIG)
        assert ("call i64 @FUN_c080(i64 %RDI.arg, i64 %RSI.arg, "
                "i64 ptrtoint (ptr @strcmp to i64))") in text
        assert "load i64, ptr inttoptr" not in text
        # GT's declaration signature wins over the lifted i64 stub.
        assert "declare i32 @strcmp(ptr, ptr)" in text
        assert "declare i64 @strcmp(i64, i64)" not in text
        if os.path.exists(canonicalize.OPT):
            assert canonicalize.verify_text(text)[0], (with_lifted_strcmp, text)


def test_non_callee_fnptr_ref_skips_defined_or_global() -> None:
    gt = """
@g = global i32 0
declare i32 @strcmp(ptr, ptr)
declare i32 @cmp_name(ptr, ptr, ptr)
define i32 @strcmp_name(ptr %a, ptr %b) {
  %r = call i32 @cmp_name(ptr %a, ptr %b, ptr @strcmp)
  ret i32 %r
}
"""
    fun_sig = canonicalize.parse_sig_line(
        "declare i64 @FUN_c080(i64, i64, i64)")
    g_fn_sig = canonicalize.parse_sig_line("declare i64 @g(i64)")

    # @g is defined as a global in GT (and even listed as a function in
    # the lifted declarations): the global definition must win, with no
    # conflicting duplicate declare.
    ctx = make_ctx(gt, gt_name="strcmp_name", level="A")
    ctx.cd.lifted_declares = {
        "FUN_c080": {"line": "declare i64 @FUN_c080(i64, i64, i64)",
                     "sig": fun_sig},
        "g": {"line": "declare i64 @g(i64)", "sig": g_fn_sig},
    }
    body = [
        "entry:",
        "  store i32 1, ptr @g, align 4",
        "  %0 = call i64 @FUN_c080(i64 %RDI.arg, i64 %RSI.arg, "
        "i64 ptrtoint (ptr @g to i64))",
        "  ret i64 %0",
    ]
    text = ctx.build(_STRCMP_NAME_LIFTED_SIG, body, _STRCMP_NAME_GT_SIG)
    assert "@g = global i32 0" in text
    assert "declare i64 @g(i64)" not in text
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(text)[0], text

    # @h is already registered in needed_globals (pre-registered global).
    ctx2 = make_ctx(gt, gt_name="strcmp_name", level="A")
    ctx2.cd.lifted_declares = {
        "FUN_c080": {"line": "declare i64 @FUN_c080(i64, i64, i64)",
                     "sig": fun_sig},
        "h": {"line": "declare i64 @h(i64)", "sig": g_fn_sig},
    }
    ctx2.register_global("h", "@h = external global i32")
    body_h = [
        "entry:",
        "  store i32 2, ptr @h, align 4",
        "  %0 = call i64 @FUN_c080(i64 %RDI.arg, i64 %RSI.arg, "
        "i64 ptrtoint (ptr @h to i64))",
        "  ret i64 %0",
    ]
    text2 = ctx2.build(
        _STRCMP_NAME_LIFTED_SIG, body_h, _STRCMP_NAME_GT_SIG)
    assert "@h = external global i32" in text2
    assert "declare i64 @h(i64)" not in text2
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(text2)[0], text2

    # Self-reference to the function defined by this module.
    ctx3 = make_ctx(gt, gt_name="strcmp_name", level="A")
    ctx3.cd.lifted_declares = {
        "FUN_c080": {"line": "declare i64 @FUN_c080(i64, i64, i64)",
                     "sig": fun_sig},
        "strcmp_name": {"line": "declare i32 @strcmp_name(ptr, ptr)",
                        "sig": _STRCMP_NAME_GT_SIG},
    }
    body_self = [
        "entry:",
        "  %self = ptrtoint ptr @strcmp_name to i64",
        "  %0 = call i64 @FUN_c080(i64 %RDI.arg, i64 %RSI.arg, i64 %self)",
        "  ret i64 %0",
    ]
    text3 = ctx3.build(
        _STRCMP_NAME_LIFTED_SIG, body_self, _STRCMP_NAME_GT_SIG)
    assert "declare i32 @strcmp_name(ptr, ptr)" not in text3
    assert "define i32 @strcmp_name(ptr %gt_arg0, ptr %gt_arg1)" in text3
    if os.path.exists(canonicalize.OPT):
        assert canonicalize.verify_text(text3)[0], text3


def test_parse_relro_got_function_slots_real_elf() -> None:
    """R_X86_64_GLOB_DAT gating: RELRO+STT_FUNC in, STT_OBJECT/!RELRO out."""
    clang = os.path.join(canonicalize.LLVM_BIN_DIR, "clang")
    if not os.path.exists(clang):
        return
    src_lib = "int ext_fn(int x) { return x + 1; }\nint ext_obj = 7;\n"
    src_main = (
        "#include <stdio.h>\n"
        "extern int ext_fn(int);\n"
        "extern int ext_obj;\n"
        "int main(void) { return ext_fn(1) + ext_obj; }\n")
    with tempfile.TemporaryDirectory() as td:
        lib_c = os.path.join(td, "libext.c")
        main_c = os.path.join(td, "main.c")
        lib_so = os.path.join(td, "libext.so")
        exe = os.path.join(td, "use_relro")
        exe_no = os.path.join(td, "use_norelro")
        with open(lib_c, "w") as fh:
            fh.write(src_lib)
        with open(main_c, "w") as fh:
            fh.write(src_main)
        r = subprocess.run(
            [clang, "-O0", "-fPIC", "-shared", lib_c, "-o", lib_so],
            capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        common = [clang, "-O0", "-fno-plt", main_c, "-L", td, "-lext",
                  f"-Wl,-rpath,{td}"]
        r = subprocess.run(common + ["-o", exe], capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        r = subprocess.run(common + ["-Wl,-z,norelro", "-o", exe_no],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

        slots = canonicalize.parse_relro_got_function_slots(exe)
        assert "ext_fn" in slots.values(), slots
        # STT_OBJECT (a data global) is never a foldable slot.
        assert "ext_obj" not in slots.values(), slots
        # Without PT_GNU_RELRO the same GLOB_DAT slots are writable.
        assert canonicalize.parse_relro_got_function_slots(exe_no) == {}


# --- bounded same-module GT callee inlining (v2e) -------------------------

_GT_TAIL_GT = """
declare i32 @helper(i32)
declare i32 @inner(i32)
define i32 @wrapper(i32 %x) {
  %r = tail call i32 @helper(i32 %x)
  ret i32 %r
}
"""

_GT_TAIL_LI_INLINED = """
declare i32 @inner(i32)
define i32 @wrapper(i32 %x) {
  %r = call i32 @inner(i32 %x)
  ret i32 %r
}
"""

_GT_TAIL_HELPER = r"""
@helper_table = private unnamed_addr constant [1 x i8] c"\01", align 1
declare i32 @inner(i32)
define i32 @helper(i32 %x) {
  %p = load i8, ptr @helper_table, align 1
  %y = zext i8 %p to i32
  %r = call i32 @inner(i32 %x)
  %s = add i32 %r, %y
  ret i32 %s
}
"""


def _gt_tail_opt_ok() -> bool:
    return os.path.exists(canonicalize.OPT)


def test_gt_tail_inline_positive_tail_and_plain_call() -> None:
    if not _gt_tail_opt_ok():
        return
    out, li_out, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": _GT_TAIL_HELPER})
    assert stats.get("gt_tail_inline_inlined") == 1, stats
    assert stats.get("gt_tail_inline_callee_helper") == 1
    assert li_out == _GT_TAIL_LI_INLINED
    # The wrapper no longer calls @helper; the inlined body calls
    # @inner, @helper_table is merged, and the module verifies.
    assert canonicalize._gt_inline_calls_in_function(out, "wrapper") == ["inner"]
    assert "@helper_table = private" in out
    assert "declare i32 @inner(i32)" in out
    assert canonicalize.verify_text(out)[0], out

    # A plain (non-tail) direct call inlines the same way.
    gt_plain = _GT_TAIL_GT.replace("tail call", "call")
    out2, _li2, stats2 = canonicalize.apply_gt_tail_inline(
        gt_plain, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": _GT_TAIL_HELPER})
    assert stats2.get("gt_tail_inline_inlined") == 1, stats2
    assert canonicalize._gt_inline_calls_in_function(out2, "wrapper") == ["inner"]
    assert canonicalize.verify_text(out2)[0], out2


def test_gt_tail_inline_negative_tgt_still_calls() -> None:
    # tgt also calls @helper: no inlining, GT text untouched.
    li_calls = """
declare i32 @helper(i32)
define i32 @wrapper(i32 %x) {
  %r = call i32 @helper(i32 %x)
  ret i32 %r
}
"""
    out, li_out, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, li_calls, "wrapper",
        gt_defs={"helper": _GT_TAIL_HELPER})
    assert out == _GT_TAIL_GT
    assert li_out == li_calls
    assert not stats.get("gt_tail_inline_inlined")
    assert stats.get("gt_tail_inline_skipped_tgt_still_calls") == 1


def test_gt_tail_inline_negative_no_definition_and_conflicts() -> None:
    # External declaration only: no GT definition anywhere.
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper", gt_defs={})
    assert out == _GT_TAIL_GT
    assert stats.get("gt_tail_inline_skipped_no_gt_definition") == 1
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper",
        bc_paths=[], gt_def_index={})
    assert out == _GT_TAIL_GT
    assert stats.get("gt_tail_inline_skipped_no_gt_definition") == 1

    # Two conflicting definitions of the same callee: skip.
    other = _GT_TAIL_HELPER.replace("%s = add i32 %r, %y",
                                    "%s = sub i32 %r, %y")
    assert other != _GT_TAIL_HELPER
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": [_GT_TAIL_HELPER, other]})
    assert out == _GT_TAIL_GT
    assert stats.get("gt_tail_inline_skipped_multiple_conflicting_definitions") == 1


def test_gt_tail_inline_negative_vararg_recursive_budget_sig() -> None:
    # Vararg callee definition.
    gt_var = _GT_TAIL_GT.replace("declare i32 @helper(i32)",
                                 "declare i32 @helper(i32, ...)")
    helper_var = """
define i32 @helper(i32 %x, ...) {
  ret i32 %x
}
"""
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        gt_var, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": helper_var})
    assert out == gt_var
    assert stats.get("gt_tail_inline_skipped_vararg_callee") == 1

    # Directly recursive callee.
    helper_rec = """
define i32 @helper(i32 %x) {
  %r = call i32 @helper(i32 %x)
  ret i32 %r
}
"""
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": helper_rec})
    assert out == _GT_TAIL_GT
    assert stats.get("gt_tail_inline_skipped_recursive_callee") == 1

    # Over the default 200-instruction budget (201 adds).
    big_body = "\n".join(f"  %v{i} = add i32 %x, {i}" for i in range(201))
    helper_big = ("define i32 @helper(i32 %x) {\n" + big_body
                  + "\n  ret i32 %v200\n}\n")
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": helper_big})
    assert out == _GT_TAIL_GT
    assert stats.get("gt_tail_inline_skipped_over_budget") == 1
    # 201 adds + the ret instruction.
    assert stats.get("gt_tail_inline_instrs_helper") == 202
    # Same guard via an explicit smaller budget on the small helper.
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": _GT_TAIL_HELPER}, max_instrs=2)
    assert out == _GT_TAIL_GT
    assert stats.get("gt_tail_inline_skipped_over_budget") == 1

    # Signature mismatch between the GT declaration and the definition.
    gt_i64 = _GT_TAIL_GT.replace("declare i32 @helper(i32)",
                                 "declare i32 @helper(i64)")
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        gt_i64, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": _GT_TAIL_HELPER})
    assert out == gt_i64
    assert stats.get("gt_tail_inline_skipped_callee_sig_mismatch") == 1


def test_gt_tail_inline_global_rename_on_conflict() -> None:
    if not _gt_tail_opt_ok():
        return
    # GT already defines @.str.1 with different contents (per-module
    # numbering); the callee's TU-local copy must be renamed, not
    # merged onto or replacing the GT global.
    gt_text = r"""
@.str.1 = private unnamed_addr constant [2 x i8] c"g\00", align 1
declare i32 @helper(i32)
define i32 @wrapper(i32 %x) {
  %r = tail call i32 @helper(i32 %x)
  ret i32 %r
}
"""
    helper_text = r"""
@.str.1 = private unnamed_addr constant [2 x i8] c"h\00", align 1
define i32 @helper(i32 %x) {
  %p = load i8, ptr @.str.1, align 1
  %y = zext i8 %p to i32
  %s = add i32 %x, %y
  ret i32 %s
}
"""
    out, _li, stats = canonicalize.apply_gt_tail_inline(
        gt_text, _GT_TAIL_LI_INLINED, "wrapper",
        gt_defs={"helper": helper_text})
    assert stats.get("gt_tail_inline_inlined") == 1, stats
    assert '@.str.1 = private unnamed_addr constant [2 x i8] c"g\\00"' in out
    assert '@.str.1.gtinl = private unnamed_addr constant [2 x i8] c"h\\00"' in out
    assert "ptr @.str.1.gtinl" in out
    assert canonicalize._gt_inline_calls_in_function(out, "wrapper") == []
    assert canonicalize.verify_text(out)[0], out


def test_gt_tail_inline_from_bc_paths() -> None:
    # End-to-end through a real .bc: definition index + llvm-extract.
    llvm_as = os.path.join(canonicalize.LLVM_BIN_DIR, "llvm-as")
    if not (os.path.exists(llvm_as) and _gt_tail_opt_ok()
            and os.path.exists(canonicalize.LLVM_EXTRACT)):
        return
    with tempfile.TemporaryDirectory() as td:
        ll_path = os.path.join(td, "helper.ll")
        bc_path = os.path.join(td, "helper.bc")
        with open(ll_path, "w") as fh:
            fh.write(_GT_TAIL_HELPER)
        r = subprocess.run([llvm_as, ll_path, "-o", bc_path],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        index = canonicalize.build_gt_definition_index([bc_path], workers=1)
        assert index.get("helper") == [bc_path]
        out, _li, stats = canonicalize.apply_gt_tail_inline(
            _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper",
            bc_paths=[bc_path], gt_def_index=index)
        assert stats.get("gt_tail_inline_inlined") == 1, stats
        assert canonicalize._gt_inline_calls_in_function(out, "wrapper") == ["inner"]
        assert canonicalize.verify_text(out)[0], out
        # Without a prebuilt index, bc_paths are scanned directly.
        out2, _li2, stats2 = canonicalize.apply_gt_tail_inline(
            _GT_TAIL_GT, _GT_TAIL_LI_INLINED, "wrapper", bc_paths=[bc_path])
        assert stats2.get("gt_tail_inline_inlined") == 1, stats2
        assert canonicalize.verify_text(out2)[0], out2


# --- C3/C4/C5: aggregate returns, global i1, float/int XMM bridge ---------

def test_sig_aggregate_return_align_c3() -> None:
    gt_sig = canonicalize.parse_sig_line(
        "declare { i64, i64 } @get_stat_mtime(ptr %0)")
    li_same = canonicalize.parse_sig_line(
        "declare { i64, i64 } @FUN_67b0(i64 %RDI.arg)")
    assert canonicalize.sig_complexity(gt_sig, li_same) is None
    assert canonicalize.sig_is_simple_for_callee(gt_sig, li_same)

    li_diff = canonicalize.parse_sig_line(
        "declare { i64, i32 } @FUN_67b0(i64 %RDI.arg)")
    reason = canonicalize.sig_complexity(gt_sig, li_diff)
    assert reason == "return_aggregate_type_{ i64, i64 }", reason
    assert not canonicalize.sig_is_simple_for_callee(gt_sig, li_diff)

    gt = """
declare { i64, i64 } @get_stat_mtime(ptr)
define { i64, i64 } @f(ptr %0) {
entry:
  %r = call { i64, i64 } @get_stat_mtime(ptr %0)
  ret { i64, i64 } %r
}
"""
    ctx = make_ctx(gt, gt_name="f", level="A")
    ctx.cd.matched_by_lifted["FUN_67b0"] = {"gt_name": "get_stat_mtime"}
    li_sig = canonicalize.parse_sig_line(
        "declare { i64, i64 } @FUN_67b0(i64 %RDI.arg)")
    ctx.cd.lifted_declares["FUN_67b0"] = {
        "line": "declare { i64, i64 } @FUN_67b0(i64 %RDI.arg)",
        "sig": li_sig,
    }
    lifted_sig = canonicalize.parse_sig_line(
        "define { i64, i64 } @f(i64 %RDI.arg)")
    gt_sig_f = canonicalize.parse_sig_line(
        "define { i64, i64 } @f(ptr %0)")
    body = [
        "entry:",
        "  %r = call { i64, i64 } @FUN_67b0(i64 %RDI.arg)",
        "  ret { i64, i64 } %r",
    ]
    out = ctx.build(lifted_sig, body, gt_sig_f)
    assert "get_stat_mtime" in ctx.stats["aligned_internal_callees"], ctx.stats
    assert not ctx.stats["unadapted_callees"], ctx.stats
    assert re.search(
        r"call \{ i64, i64 \} @get_stat_mtime\(ptr %canon\.cv\d+\)", out), out
    _llvm22_opt_verify(out)


def test_global_i1_load_i8_normalized_c4() -> None:
    gt = """
@input_swap = internal unnamed_addr global i1 false, align 1

define i32 @f(ptr %0) {
entry:
  %g = load i1, ptr @input_swap, align 1
  %z = zext i1 %g to i32
  ret i32 %z
}
"""
    objects = [{"name": "input_swap", "addr": 74586, "size": 1,
                "section": ".bss"}]
    ctx = make_ctx(gt, gt_name="f", level="A", objects=objects)
    gt_sig = canonicalize.parse_sig_line("define i32 @f(ptr %0)")
    li_sig = canonicalize.parse_sig_line("define i32 @f(i64 %RDI.arg)")
    body = [
        "entry:",
        "  %v = load i8, ptr inttoptr (i64 74586 to ptr), align 1",
        "  %z = zext i8 %v to i32",
        "  ret i32 %z",
    ]
    out = ctx.build(li_sig, body, gt_sig)
    assert ctx.stats["i1_global_load_lowered"] == 1, ctx.stats
    assert re.search(
        r"%canon\.i1g\d+ = load i1, ptr @input_swap, align 1", out), out
    assert re.search(
        r"%v = zext i1 %canon\.i1g\d+ to i8", out), out
    assert "load i8, ptr @input_swap" not in out
    assert ("@input_swap = internal unnamed_addr global i1 false, align 1"
            in out)
    _llvm22_opt_verify(out)
    ok, opt_out, err = canonicalize.opt_pass(out, "instcombine,dce")
    assert ok, err
    _llvm22_opt_verify(opt_out)

    # Conservative: a direct ``store i8`` to the same global is never
    # rewritten (no faithful single-bit truncation); the whole global
    # is skipped, including its loads.
    ctx2 = make_ctx(gt, gt_name="f", level="A")
    li_sig2 = canonicalize.parse_sig_line(
        "define i32 @f(i64 %RDI.arg, i8 %RDX)")
    body2 = [
        "entry:",
        "  store i8 %RDX, ptr @input_swap, align 1",
        "  %v = load i8, ptr @input_swap, align 1",
        "  %z = zext i8 %v to i32",
        "  ret i32 %z",
    ]
    out2 = ctx2.build(li_sig2, body2, gt_sig)
    assert ctx2.stats["i1_global_load_lowered"] == 0, ctx2.stats
    assert ctx2.stats["i1_global_store_lowered"] == 0, ctx2.stats
    assert "store i8 %RDX, ptr @input_swap, align 1" in out2, out2
    assert "load i8, ptr @input_swap, align 1" in out2, out2
    assert "trunc i8" not in out2
    assert "load i1" not in out2
    _llvm22_opt_verify(out2)

    # A ``store i1`` is already type-correct and does not disqualify a
    # direct i8 load from being normalized.
    ctx2b = make_ctx(gt, gt_name="f", level="A")
    li_sig2b = canonicalize.parse_sig_line(
        "define i32 @f(i64 %RDI.arg, i1 %bit)")
    body2b = [
        "entry:",
        "  store i1 %bit, ptr @input_swap, align 1",
        "  %v = load i8, ptr @input_swap, align 1",
        "  %z = zext i8 %v to i32",
        "  ret i32 %z",
    ]
    out2b = ctx2b.build(li_sig2b, body2b, gt_sig)
    assert ctx2b.stats["i1_global_load_lowered"] == 1, ctx2b.stats
    assert "store i1 %bit, ptr @input_swap, align 1" in out2b, out2b
    assert re.search(r"load i1, ptr @input_swap, align 1", out2b), out2b
    _llvm22_opt_verify(out2b)

    # Negative: a GEP / interior access must not be rewritten.
    ctx3 = make_ctx(gt, gt_name="f", level="A", objects=objects)
    body3 = [
        "entry:",
        "  %p = getelementptr inbounds i8, ptr inttoptr (i64 74586 to ptr), i64 1",
        "  %v = load i8, ptr %p, align 1",
        "  %z = zext i8 %v to i32",
        "  ret i32 %z",
    ]
    out3 = ctx3.build(li_sig, body3, gt_sig)
    assert ctx3.stats["i1_global_load_lowered"] == 0, ctx3.stats
    assert "load i8, ptr %p" in out3
    assert "zext i1" not in out3
    _llvm22_opt_verify(out3)

    # Negative: volatile access is not an ordinary scalar access.
    ctx4 = make_ctx(gt, gt_name="f", level="A")
    body4 = [
        "entry:",
        "  %v = load volatile i8, ptr @input_swap, align 1",
        "  %z = zext i8 %v to i32",
        "  ret i32 %z",
    ]
    out4 = ctx4.build(li_sig, body4, gt_sig)
    assert ctx4.stats["i1_global_load_lowered"] == 0, ctx4.stats
    assert "load volatile i8, ptr @input_swap" in out4
    _llvm22_opt_verify(out4)

    # Negative: a GT global declared i8 (not i1) is left untouched.
    gt_i8 = gt.replace("global i1 false", "global i8 0")
    ctx5 = make_ctx(gt_i8, gt_name="f", level="A", objects=objects)
    out5 = ctx5.build(li_sig, body, gt_sig)
    assert ctx5.stats["i1_global_load_lowered"] == 0, ctx5.stats
    assert "load i8, ptr @input_swap" in out5
    _llvm22_opt_verify(out5)


def test_global_i1_multi_globals_unique_temps_c4() -> None:
    # Two GT ``global i1`` symbols accessed in one function must share
    # the fresh-name set/counter: ``%canon.i1g1`` etc. must never be
    # defined twice (the old per-global set lost the leading ``%`` and
    # restarted its counter for each symbol).
    gt = """
@a = internal unnamed_addr global i1 false, align 1
@b = internal unnamed_addr global i1 false, align 1

define i32 @f(ptr %0) {
entry:
  %ga = load i1, ptr @a, align 1
  %gb = load i1, ptr @b, align 1
  %za = zext i1 %ga to i32
  %zb = zext i1 %gb to i32
  %s = add i32 %za, %zb
  ret i32 %s
}
"""
    objects = [
        {"name": "a", "addr": 74586, "size": 1, "section": ".bss"},
        {"name": "b", "addr": 74587, "size": 1, "section": ".bss"},
    ]
    ctx = make_ctx(gt, gt_name="f", level="A", objects=objects)
    gt_sig = canonicalize.parse_sig_line("define i32 @f(ptr %0)")
    li_sig = canonicalize.parse_sig_line("define i32 @f(i64 %RDI.arg)")
    body = [
        "entry:",
        "  %va = load i8, ptr inttoptr (i64 74586 to ptr), align 1",
        "  %vb = load i8, ptr inttoptr (i64 74587 to ptr), align 1",
        "  %za = zext i8 %va to i32",
        "  %zb = zext i8 %vb to i32",
        "  %s = add i32 %za, %zb",
        "  ret i32 %s",
    ]
    out = ctx.build(li_sig, body, gt_sig)
    assert ctx.stats["i1_global_load_lowered"] == 2, ctx.stats
    assert "load i8, ptr @a" not in out, out
    assert "load i8, ptr @b" not in out, out
    assert re.search(r"load i1, ptr @a, align 1", out), out
    assert re.search(r"load i1, ptr @b, align 1", out), out
    defs = re.findall(
        r"^\s*(%canon\.i1g\d+)\s*=\s*load i1", out, re.M)
    assert len(defs) == 2 and len(set(defs)) == 2, (defs, out)
    assert set(defs) == {"%canon.i1g1", "%canon.i1g2"}, defs
    _llvm22_opt_verify(out)


def test_sig_float_int_bridge_c5() -> None:
    # Positive: float/double GT parameters backed by sufficiently wide
    # integer XMM slots align at both the signature and IR levels.
    cases = [
        ("i128", "float", "i32", True, True),
        ("i64", "float", "i32", True, True),
        ("i32", "float", "i32", False, False),
        ("i128", "double", "i64", True, True),
        ("i64", "double", "i64", False, False),
    ]
    for src_ty, gt_ty, mid_ty, need_trunc, need_zext in cases:
        gt_sig = canonicalize.parse_sig_line(
            f"declare i32 @use({gt_ty})")
        li_sig = canonicalize.parse_sig_line(
            f"declare i32 @FUN_use({src_ty})")
        assert canonicalize.sig_complexity(gt_sig, li_sig) is None
        assert canonicalize.sig_is_simple_for_callee(gt_sig, li_sig)

        gt = f"""
declare i32 @use({gt_ty})
define void @f({gt_ty} %x) {{
entry:
  %r = call i32 @use({gt_ty} %x)
  ret void
}}
"""
        ctx = make_ctx(gt, gt_name="f", level="A")
        ctx.cd.matched_by_lifted["FUN_use"] = {"gt_name": "use"}
        ctx.cd.lifted_declares["FUN_use"] = {
            "line": f"declare i32 @FUN_use({src_ty})",
            "sig": li_sig,
        }
        lifted_sig = canonicalize.parse_sig_line(
            f"define void @f({src_ty} %v)")
        gt_sig_f = canonicalize.parse_sig_line(
            f"define void @f({gt_ty} %x)")
        body = [
            "entry:",
            f"  %r = call i32 @FUN_use({src_ty} %v)",
            "  ret void",
        ]
        out = ctx.build(lifted_sig, body, gt_sig_f)
        assert "use" in ctx.stats["aligned_internal_callees"], ctx.stats
        assert not ctx.stats["unadapted_callees"], ctx.stats
        # Call-site arg: [trunc iW to i32/i64;] bitcast i32/i64 to float/double.
        if need_trunc:
            assert re.search(
                rf"%canon\.cv\d+ = trunc {src_ty} %v to {mid_ty}", out), out
        else:
            assert f"trunc {src_ty.replace('i', 'i')} %v to {mid_ty}" not in out
        assert re.search(
            rf"%canon\.cv\d+ = bitcast {mid_ty} (?:%v|%canon\.cv\d+) to {gt_ty}",
            out), out
        assert re.search(
            rf"call i32 @use\({gt_ty} %canon\.cv\d+\)", out), out
        # Wrapper param: bitcast float/double to i32/i64 [; zext to iW].
        assert re.search(
            rf"%canon\.wrap\d+ = bitcast {gt_ty} %gt_arg0 to {mid_ty}",
            out), out
        if need_zext:
            assert re.search(
                rf"%canon\.wrap\d+ = zext {mid_ty} %canon\.wrap\d+ to {src_ty}",
                out), out
        _llvm22_opt_verify(out)

    # Negative: insufficient widths are rejected and never bridged.
    for gt_ty, src_ty in (("float", "i16"), ("double", "i32")):
        gt_sig = canonicalize.parse_sig_line(
            f"declare i32 @use({gt_ty})")
        li_sig = canonicalize.parse_sig_line(
            f"declare i32 @FUN_use({src_ty})")
        reason = canonicalize.sig_complexity(gt_sig, li_sig)
        assert reason == (
            f"param0_float_type_{gt_ty}_lifted_{src_ty}"), reason
        assert not canonicalize.sig_is_simple_for_callee(gt_sig, li_sig)

        gt = f"""
declare i32 @use({gt_ty})
define void @f(ptr %x) {{
entry:
  ret void
}}
"""
        ctx = make_ctx(gt, gt_name="f", level="A")
        ctx.cd.matched_by_lifted["FUN_use"] = {"gt_name": "use"}
        ctx.cd.lifted_declares["FUN_use"] = {
            "line": f"declare i32 @FUN_use({src_ty})",
            "sig": li_sig,
        }
        lifted_sig = canonicalize.parse_sig_line("define void @f(ptr %x)")
        gt_sig_f = canonicalize.parse_sig_line("define void @f(ptr %x)")
        body = [
            "entry:",
            f"  %r = call i32 @FUN_use({src_ty} 0)",
            "  ret void",
        ]
        out = ctx.build(lifted_sig, body, gt_sig_f)
        assert any(u.startswith("use:") for u in ctx.stats["unadapted_callees"]), \
            ctx.stats
        assert f"call i32 @use({src_ty} 0)" in out, out
        assert "to float" not in out and "to double" not in out
        _llvm22_opt_verify(out)


def test_sysv_xmm_float_slot_binding_c5() -> None:
    # SysV slot decoding/class: XMM/YMM/ZMM vector slots normalize to
    # XMMn; sufficiently wide integer payloads on those slots belong to
    # the float class and bind to a GT float/double parameter.
    gt_sig = canonicalize.parse_sig_line(
        "declare void @f(ptr %0, float %1, i64 %2)")
    lifted_sig = canonicalize.parse_sig_line(
        "define void @f(i64 %XMM0.arg, i64 %RSI.arg)")
    assert canonicalize._sysv_wrapper_arg_map(
        gt_sig["params"], lifted_sig["params"]) == [1, 2]
    assert canonicalize.sig_complexity(gt_sig, lifted_sig) is None
    assert canonicalize.sig_is_simple_for_callee(gt_sig, lifted_sig)

    for vec, ty, gt_ty in (
            ("XMM0", "i32", "float"),
            ("YMM0", "i64", "double"),
            ("ZMM0", "i128", "double")):
        gt_b = canonicalize.parse_sig_line(
            f"declare void @f(ptr %0, {gt_ty} %1, i64 %2)")
        li_b = canonicalize.parse_sig_line(
            f"define void @f({ty} %{vec}.arg, i64 %RSI.arg)")
        assert canonicalize._sysv_wrapper_arg_map(
            gt_b["params"], li_b["params"]) == [1, 2]
        assert canonicalize.sig_is_simple_for_callee(gt_b, li_b)

    # Insufficient integer width on an XMM slot is rejected.
    gt_double = canonicalize.parse_sig_line(
        "declare void @f(ptr %0, double %1, i64 %2)")
    li_narrow = canonicalize.parse_sig_line(
        "define void @f(i32 %XMM0.arg, i64 %RSI.arg)")
    assert canonicalize._sysv_wrapper_arg_map(
        gt_double["params"], li_narrow["params"]) is None
    assert not canonicalize.sig_is_simple_for_callee(
        gt_double, li_narrow)

    # A named integer register slot cannot satisfy a GT float parameter
    # even when its width would be sufficient.
    gt_ff = canonicalize.parse_sig_line(
        "declare void @f(ptr %0, float %1, i64 %2)")
    li_intslots = canonicalize.parse_sig_line(
        "define void @f(i64 %RSI.arg, i64 %RDX.arg)")
    assert canonicalize._sysv_wrapper_arg_map(
        gt_ff["params"], li_intslots["params"]) is None
    assert not canonicalize.sig_is_simple_for_callee(gt_ff, li_intslots)

    # Internal callee call-site: lifted FUN_f has only XMM0.arg / RSI.arg
    # because the leading GT ``ptr`` param is dead.  XMM0.arg must bind
    # to GT param 1 (float) and RSI.arg to GT param 2 (i64); the dead
    # ptr is padded with null, never fed the float slot.
    gt_module = """
declare void @f(ptr, float, i64)
define void @entry(ptr %p, float %fl, i64 %z) {
entry:
  call void @f(ptr %p, float %fl, i64 %z)
  ret void
}
"""
    ctx = make_ctx(gt_module, gt_name="entry", level="A")
    gt_sig_f = canonicalize.parse_sig_line(
        "declare void @f(ptr, float, i64)")
    li_sig_f = canonicalize.parse_sig_line(
        "define void @FUN_f(i64 %XMM0.arg, i64 %RSI.arg)")
    ctx.plans["FUN_f"] = {
        "decl_name": "f", "decl_line": None, "aligned": True,
        "internal": True, "ret": "void",
        "param_types": list(gt_sig_f["param_types"]),
        "vararg": False, "cc": None, "noreturn": False,
        "gt_sig": gt_sig_f, "lifted_sig": li_sig_f,
        "gt_tail_types": {},
    }
    line = "  call void @FUN_f(i64 %xmm_bits, i64 %z_raw)"
    text = joined(ctx.transform_call_line(line, set()))
    assert ctx.stats.get("sysv_callee_binding") == 1, ctx.stats
    assert "trunc i64 %xmm_bits to i32" in text, text
    assert re.search(
        r"%canon\.cv\d+ = bitcast i32 %canon\.cv\d+ to float",
        text), text
    assert re.search(
        r"call void @f\(ptr null, float %canon\.cv\d+, i64 %z_raw\)",
        text), text
    li_module = (
        "declare void @f(ptr, float, i64)\n"
        "define void @entry(i64 %xmm_bits, i64 %z_raw) {\n"
        + text + "\n  ret void\n}\n"
    )
    _llvm22_opt_verify(li_module)

    # Entry wrapper: the same signatures produce a wrapper forwarding
    # GT float %live into lifted %XMM0.arg and GT %z into %RSI.arg.
    gt_entry = """
define void @f(ptr %dead, float %live, i64 %z) {
entry:
  ret void
}
"""
    ctx2 = make_ctx(gt_entry, gt_name="f", level="A")
    gt_entry_sig = canonicalize.parse_sig_line(
        "define void @f(ptr %dead, float %live, i64 %z)")
    li_entry_sig = canonicalize.parse_sig_line(
        "define void @f(i64 %XMM0.arg, i64 %RSI.arg)")
    assert canonicalize.sig_complexity(gt_entry_sig, li_entry_sig) is None
    assert canonicalize.sig_is_simple_for_callee(
        gt_entry_sig, li_entry_sig)
    out = ctx2.build(li_entry_sig, ["entry:", "  ret void"], gt_entry_sig)
    assert re.search(
        r"define internal void @f_lifted\(i64 %XMM0\.arg, "
        r"i64 %RSI\.arg\)", out), out
    assert re.search(
        r"define void @f\(ptr %gt_arg0, float %gt_arg1, i64 %gt_arg2\)",
        out), out
    assert re.search(
        r"%canon\.wrap\d+ = bitcast float %gt_arg1 to i32", out), out
    assert re.search(
        r"%canon\.wrap\d+ = zext i32 %canon\.wrap\d+ to i64", out), out
    assert re.search(
        r"call void @f_lifted\(i64 %canon\.wrap\d+, i64 %gt_arg2\)",
        out), out
    assert "@f_lifted(ptr" not in out, out
    _llvm22_opt_verify(out)


# --- linked symbol extraction + compiler suffix normalisation -----------

def test_strip_compiler_suffix_common_and_stacked() -> None:
    assert canonicalize.strip_compiler_suffix("foo") == "foo"
    for name in (
            "foo.part.0", "foo.cold", "foo.cold.1", "foo.isra.12",
            "foo.constprop.3", "foo.llvm.123456", "foo.lto_priv.0",
            "foo.localalias", "foo.localalias.0", "foo.clone.7",
            "foo.part.0.cold.2.isra.1.llvm.42",
            "foo.lto_priv.0.localalias.isra.2.cold.1"):
        assert canonicalize.strip_compiler_suffix(name) == "foo", name


def test_parse_readelf_symtab_block_strict() -> None:
    nsv = _nsv()
    dynsym_only = """
Symbol table '.dynsym' contains 2 entries:
   Num:    Value          Size Type    Bind   Vis      Ndx Name
     0: 0000000000000000     0 NOTYPE  LOCAL  DEFAULT  UND
     1: 0000000000000000     0 FUNC    GLOBAL DEFAULT  UND gets
"""
    assert nsv._parse_readelf_symtab_output(dynsym_only) is None
    symtab = """
Symbol table '.dynsym' contains 1 entries:
   Num:    Value          Size Type    Bind   Vis      Ndx Name
     0: 0000000000000000     0 FUNC    GLOBAL DEFAULT  UND gets
Symbol table '.symtab' contains 9 entries:
   Num:    Value          Size Type    Bind   Vis      Ndx Name
     0: 0000000000000000     0 NOTYPE  LOCAL  DEFAULT  UND
     1: 0000000000000000     0 FILE    LOCAL  DEFAULT  ABS file.c
     2: 0000000000000000     0 SECTION LOCAL  DEFAULT    1 .text
     3: 0000000000000010    16 FUNC    LOCAL  DEFAULT    1 local_fn
     4: 0000000000000020    16 FUNC    GLOBAL DEFAULT    1 global_fn
     5: 0000000000000030    16 FUNC    WEAK   DEFAULT    1 weak_fn
     6: 0000000000000040    16 OBJECT  GLOBAL DEFAULT    2 obj_table
     7: 0000000000000050    16 GNU_IFUNC GLOBAL DEFAULT 1 ifunc_fn
     8: 0000000000000060    16 LOOS    GLOBAL DEFAULT    1 os_sym
     9: 0000000000000000     0 FUNC    GLOBAL DEFAULT  UND ext_undef
"""
    parsed = nsv._parse_readelf_symtab_output(symtab)
    assert parsed == {
        "local_fn", "global_fn", "weak_fn", "obj_table",
        "ifunc_fn", "os_sym"}
    # A malformed line inside the .symtab block is a parse failure.
    broken = symtab.replace(
        "     4: 0000000000000020    16 FUNC    GLOBAL DEFAULT    1 global_fn",
        "     garbage line")
    assert nsv._parse_readelf_symtab_output(broken) is None


def test_extract_linked_funcs_symtab_object_and_dynsym_only() -> None:
    nsv = _nsv()
    assert nsv.extract_linked_funcs("/nonexistent/elf.debug") is None
    clang = os.path.join(canonicalize.LLVM_BIN_DIR, "clang")
    if not os.path.exists(clang):
        return
    src = (
        "static int local_fn(int x) { return x + 1; }\n"
        "int global_fn(int x) { return x + 2; }\n"
        "__attribute__((weak)) int weak_fn(int x) { return x + 3; }\n"
        "int obj_table[4] = {1, 2, 3, 4};\n"
        "extern int extern_undef(int);\n"
        "int caller(int x) { return local_fn(x) + global_fn(x) + "
        "weak_fn(x) + obj_table[0] + extern_undef(x); }\n")
    with tempfile.TemporaryDirectory() as td:
        c_path = os.path.join(td, "sym.c")
        o_path = os.path.join(td, "sym.o")
        so_path = os.path.join(td, "sym.so")
        with open(c_path, "w") as fh:
            fh.write(src)
        r = subprocess.run([clang, "-O0", "-c", c_path, "-o", o_path],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        linked = nsv.extract_linked_funcs(
            o_path, {"matched": [{"gt_name": "gt_alias"}]})
        assert {"local_fn", "global_fn", "weak_fn",
                "obj_table", "caller", "gt_alias"} <= linked, linked
        # Undefined external references are filtered out.
        assert "extern_undef" not in linked

        # Symbol-table clone suffixes are normalised to their base names.
        asm_path = os.path.join(td, "suffix.s")
        asm_o = os.path.join(td, "suffix.o")
        with open(asm_path, "w") as fh:
            fh.write(
                ".text\n"
                ".globl clone_fn.part.0.isra.1.cold.2\n"
                ".type clone_fn.part.0.isra.1.cold.2,@function\n"
                "clone_fn.part.0.isra.1.cold.2:\n"
                "  ret\n"
                ".globl table.lto_priv.0\n"
                ".type table.lto_priv.0,@object\n"
                "table.lto_priv.0:\n"
                "  .zero 8\n")
        r = subprocess.run([clang, "-c", asm_path, "-o", asm_o],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        linked_clone = nsv.extract_linked_funcs(asm_o)
        assert "clone_fn.part.0.isra.1.cold.2" in linked_clone
        assert "clone_fn" in linked_clone
        assert "table.lto_priv.0" in linked_clone
        assert "table" in linked_clone

        # Stripped ELF carrying only .dynsym: no authoritative .symtab,
        # so extraction must return None (full-scan fallback).
        r = subprocess.run(
            [clang, "-O0", "-shared", "-fPIC", c_path, "-o", so_path],
            capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        strip_bin = shutil.which("strip")
        assert strip_bin is not None
        r = subprocess.run([strip_bin, "--strip-all", so_path],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        assert nsv.extract_linked_funcs(so_path) is None


def test_analyze_demanded_linked_data_only_tu_address_taken() -> None:
    target_def = """
define i64 @target(ptr %p) {
  ret i64 7
}
"""
    unlinked_observer = """
declare i64 @target(ptr)
define void @obs(ptr %p, ptr %out) {
  %r = call i64 @target(ptr %p)
  store i64 %r, ptr %out
  ret void
}
"""
    data_variants = {
        "global": (
            "@linked_table = global ptr @target\n", "linked_table"),
        "constant": (
            "@linked_const = private unnamed_addr constant ptr @target\n",
            "linked_const"),
    }
    with tempfile.TemporaryDirectory() as td:
        paths = _assemble_bcs(td, {
            "def": target_def,
            "obs": unlinked_observer,
            "data_global": "declare i64 @target(ptr)\n"
                           + data_variants["global"][0],
        })
        if paths is None:
            return
        for transitive in (False, True):
            # Linked data-only TU (no define body, only an STT_OBJECT
            # symbol whose global table takes @target's address):
            # address_taken=True and full width, regardless of the
            # unlinked 64-bit observer being filtered.
            info = canonicalize.analyze_demanded(
                {"target": "i64"}, list(paths.values()),
                linked_funcs={"target", "linked_table"},
                transitive_ret=transitive)
            e = info["target"]
            assert e["address_taken"] is True, e
            assert e["demanded_width"] == 64, e
            assert e["filtered_unlinked_defines"] == 1, e
            assert e["filtered_unlinked_call_sites"] == 1, e
            assert e["n_direct_calls"] == 0, e
            # Negative: table object not linked -> its TU is not
            # scanned, unlinked observer filtered, demand stays 0.
            info = canonicalize.analyze_demanded(
                {"target": "i64"}, list(paths.values()),
                linked_funcs={"target"}, transitive_ret=transitive)
            e = info["target"]
            assert e["address_taken"] is False, e
            assert e["demanded_width"] == 0, e

        # Same with a `constant` global object definition.
        const_path = os.path.join(td, "const_only.bc")
        _paths2 = _assemble_bcs(td, {
            "const_data": "declare i64 @target(ptr)\n"
                          + data_variants["constant"][0]})
        if _paths2 is None:
            return
        info = canonicalize.analyze_demanded(
            {"target": "i64"},
            [paths["def"], _paths2["const_data"]],
            linked_funcs={"target", "linked_const"}, transitive_ret=True)
        e = info["target"]
        assert e["address_taken"] is True, e
        assert e["demanded_width"] == 64, e


def test_analyze_demanded_same_name_static_multiple_tus() -> None:
    texts = {
        "tu_store": """
declare i64 @target(ptr)
define i64 @helper(ptr %p) {
  %r = call i64 @target(ptr %p)
  store i64 %r, ptr %p
  ret i64 0
}
""",
        "tu_ignore": """
declare i64 @target(ptr)
define i64 @helper(ptr %p) {
  %r = call i64 @target(ptr %p)
  ret i64 0
}
""",
        "tu_archive_same_name": """
declare i64 @target(ptr)
define i64 @helper(ptr %p) {
  %r = call i64 @target(ptr %p)
  store i64 %r, ptr %p
  ret i64 0
}
""",
        "tu_target": """
define i64 @target(ptr %p) {
  ret i64 1
}
""",
    }
    with tempfile.TemporaryDirectory() as td:
        paths = _assemble_bcs(td, texts)
        if paths is None:
            return
        info = canonicalize.analyze_demanded(
            {"target": "i64"}, list(paths.values()),
            linked_funcs={"helper", "target", "tu_store"},
            transitive_ret=True)
        e = info["target"]
        # Every TU defining the linked static name @helper is scanned
        # (including the archive TU with the identical name).
        assert e["n_direct_calls"] == 3, e
        assert e["demanded_width"] == 64, e


# --- demanded_bits_in_function pointer/address sinks --------------------

def test_demanded_pointer_return_uses_full_64bit_mask() -> None:
    body = [
        "define ptr @f(ptr %p) {",
        "  %r = call ptr @target(ptr %p)",
        "  ret ptr %r",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(body, {"%r": None})
    assert masks["%r"] == (1 << 64) - 1
    masks = canonicalize.demanded_bits_in_function(body, {"%r": 64})
    assert masks["%r"] == (1 << 64) - 1


def test_demanded_store_and_load_address_sinks() -> None:
    full = (1 << 64) - 1
    # Store target-address SSA (stored value is a constant): the
    # address provenance depends on @target's return value.
    body = [
        "define void @f(ptr %p) {",
        "  %r = call i64 @target(ptr %p)",
        "  %q = inttoptr i64 %r to ptr",
        "  store i32 0, ptr %q, align 4",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(body, {"%r": 64})
    assert masks["%r"] == full

    # Store volatile/atomic and syncscope forms: both stored value and
    # target-address SSA are observable sinks.
    for store_instr in (
            "  store volatile i64 %r, ptr %out, align 8",
            "  store atomic i64 %r, ptr %out syncscope(\"singlethread\") "
            "seq_cst, align 8"):
        body_val = [
            "define void @f(ptr %p, ptr %out) {",
            "  %r = call i64 @target(ptr %p)",
            store_instr,
            "  ret void",
            "}",
        ]
        masks = canonicalize.demanded_bits_in_function(body_val, {"%r": 64})
        assert masks["%r"] == full, (store_instr, masks)
    for store_instr in (
            "  store volatile i32 0, ptr %q, align 4",
            "  store atomic i32 0, ptr %q syncscope(\"singlethread\") "
            "seq_cst, align 4"):
        body_addr = [
            "define void @f(ptr %p) {",
            "  %r = call i64 @target(ptr %p)",
            "  %q = inttoptr i64 %r to ptr",
            store_instr,
            "  ret void",
            "}",
        ]
        masks = canonicalize.demanded_bits_in_function(body_addr, {"%r": 64})
        assert masks["%r"] == full, (store_instr, masks)

    # Loads from a non-alloca pointer: the address is an observable
    # sink even when the loaded result is unused, and volatile/atomic
    # loads likewise expose their address.
    for load_instr in (
            "  %v = load i32, ptr %q, align 4",
            "  %v = load volatile i32, ptr %q, align 4",
            "  %v = load atomic i32, ptr %q syncscope(\"singlethread\") "
            "acquire, align 4"):
        body_load = [
            "define void @f(ptr %p) {",
            "  %r = call i64 @target(ptr %p)",
            "  %q = inttoptr i64 %r to ptr",
            load_instr,
            "  ret void",
            "}",
        ]
        masks = canonicalize.demanded_bits_in_function(body_load, {"%r": 64})
        assert masks["%r"] == full, (load_instr, masks)

    # Negative: a store into a non-escaping local alloca is neither a
    # value nor an address sink by itself (only its loads propagate).
    body_alloca = [
        "define void @f(ptr %p) {",
        "  %slot = alloca i64, align 8",
        "  %r = call i64 @target(ptr %p)",
        "  store i64 %r, ptr %slot, align 8",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(body_alloca, {"%r": 64})
    assert masks["%r"] == 0, masks


def test_demanded_multi_store_alloca_and_modifiers() -> None:
    # Two stores with different stored SSAs: a load demand propagates
    # to every stored SSA (not only one).
    body = [
        "define void @f(ptr %p, ptr %out) {",
        "  %slot = alloca i64, align 16",
        "  %r1 = call i64 @target1(ptr %p)",
        "  %r2 = call i64 @target2(ptr %p)",
        "  store i64 %r1, ptr %slot, align 8",
        "  store i64 %r2, ptr %slot, align 8",
        "  %v = load i64, ptr %slot, align 8",
        "  %t = trunc i64 %v to i32",
        "  store i32 %t, ptr %out, align 4",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body, {"%r1": 64, "%r2": 64}, ret_demand_mask=0)
    assert canonicalize.mask_to_width(masks["%r1"], 64) == 32
    assert canonicalize.mask_to_width(masks["%r2"], 64) == 32

    # volatile/atomic modifiers are skipped before taking the real
    # access type, so a matching volatile/atomic slot still traces.
    for store_instr in (
            "  store volatile i64 %r, ptr %slot, align 8",
            "  store atomic i64 %r, ptr %slot syncscope(\"singlethread\") "
            "seq_cst, align 8"):
        body_mod = [
            "define i32 @f(ptr %p) {",
            "  %slot = alloca i64, align 8",
            "  %r = call i64 @target(ptr %p)",
            store_instr,
            "  %v = load i64, ptr %slot, align 8",
            "  %t = trunc i64 %v to i32",
            "  ret i32 %t",
            "}",
        ]
        masks = canonicalize.demanded_bits_in_function(body_mod, {"%r": 64})
        assert canonicalize.mask_to_width(masks["%r"], 64) == 32, (
            store_instr, masks)

    # Unknown-width (ptr) slot: conservatively pass the full 64-bit
    # width to every stored SSA even without an observed load result.
    body_ptr = [
        "define void @f(ptr %p) {",
        "  %slot = alloca ptr, align 8",
        "  %r = call ptr @target(ptr %p)",
        "  store ptr %r, ptr %slot, align 8",
        "  %v = load ptr, ptr %slot, align 8",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body_ptr, {"%r": None}, ret_demand_mask=0)
    assert masks["%r"] == (1 << 64) - 1


def test_demanded_indirect_call_and_inline_asm_all_ssa_sinks() -> None:
    full = (1 << 64) - 1
    body_indirect = [
        "define void @f(ptr %fp, ptr %p) {",
        "  %r1 = call i64 @target1(ptr %p)",
        "  %r2 = call i64 @target2(ptr %p)",
        "  %fp = inttoptr i64 %r1 to ptr",
        "  call void %fp(i64 %r2)",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body_indirect, {"%r1": 64, "%r2": 64})
    assert masks["%r1"] == full
    assert masks["%r2"] == full
    body_asm = [
        "define void @f(ptr %p) {",
        "  %r1 = call i64 @target1(ptr %p)",
        "  %r2 = call i64 @target2(ptr %p)",
        "  %s = call i64 asm sideeffect \"add $1, $0\", \"=r,r\""
        "(i64 %r1, i64 %r2)",
        "  ret void",
        "}",
    ]
    masks = canonicalize.demanded_bits_in_function(
        body_asm, {"%r1": 64, "%r2": 64})
    assert masks["%r1"] == full
    assert masks["%r2"] == full


def test_analyze_demanded_transitive_recursive_cycle_terminates() -> None:
    child = """
define i64 @A(i64 %x, ptr %p) {
entry:
  %c = icmp eq i64 %x, 0
  br i1 %c, label %base, label %rec
base:
  ret i64 1
rec:
  %r = call i64 @B(i64 %x, ptr %p)
  %y = add i64 %r, 1
  ret i64 %y
}
define i64 @B(i64 %x, ptr %p) {
entry:
  %c = icmp eq i64 %x, 0
  br i1 %c, label %base, label %rec
base:
  ret i64 2
rec:
  %r = call i64 @A(i64 %x, ptr %p)
  %y = add i64 %r, 2
  ret i64 %y
}
"""
    root_dead = """
declare i64 @B(i64, ptr)
define void @main(ptr %p) {
  %r = call i64 @B(i64 1, ptr %p)
  ret void
}
"""
    root_live = """
declare i64 @B(i64, ptr)
define i64 @main(ptr %p) {
  %r = call i64 @B(i64 1, ptr %p)
  ret i64 %r
}
"""
    self_rec = """
define i64 @R(i64 %x, ptr %p) {
entry:
  %c = icmp eq i64 %x, 0
  br i1 %c, label %base, label %rec
base:
  ret i64 1
rec:
  %r = call i64 @R(i64 %x, ptr %p)
  %y = add i64 %r, 1
  ret i64 %y
}
"""
    root_self_dead = """
declare i64 @R(i64, ptr)
define void @main(ptr %p) {
  %r = call i64 @R(i64 1, ptr %p)
  ret void
}
"""
    root_self_live = """
declare i64 @R(i64, ptr)
define i64 @main(ptr %p) {
  %r = call i64 @R(i64 1, ptr %p)
  ret i64 %r
}
"""
    with tempfile.TemporaryDirectory() as td:
        for root_text, expected in ((root_dead, 0), (root_live, 64)):
            paths = _assemble_bcs(td, {"child": child, "root": root_text})
            if paths is None:
                return
            info = canonicalize.analyze_demanded(
                {"A": "i64", "B": "i64"}, list(paths.values()),
                linked_funcs={"main", "A", "B"}, transitive_ret=True)
            assert info["A"]["demanded_width"] == expected, info
            assert info["B"]["demanded_width"] == expected, info
        for root_text, expected in ((root_self_dead, 0),
                                    (root_self_live, 64)):
            paths = _assemble_bcs(td, {"child": self_rec,
                                       "root": root_text})
            if paths is None:
                return
            info = canonicalize.analyze_demanded(
                {"R": "i64"}, list(paths.values()),
                linked_funcs={"main", "R"}, transitive_ret=True)
            assert info["R"]["demanded_width"] == expected, info


def test_canonicalize_one_pair_meta_passthrough() -> None:
    orig = canonicalize.generate_gt_ll
    canonicalize.generate_gt_ll = (
        lambda gt_name, bc_path, gt_path: (False, "stub", ["llvm-extract"]))
    try:
        info = {
            "demanded_ret": "i32",
            "demanded_width": 32,
            "transitive_ret": True,
            "filtered_unlinked_call_sites": 2,
            "transitive_dead_callers": 1,
        }
        matched = {
            "gt_name": "f", "lifted_name": "FUN_1", "addr": "0x1000",
            "size": 4, "gt_bc_path": None,
        }
        with tempfile.TemporaryDirectory() as td:
            meta = canonicalize.canonicalize_one_pair(
                types.SimpleNamespace(), matched,
                os.path.join(td, "pair"), demanded_info=info)
            assert meta["demanded_ret"] == "i32"
            assert meta["demanded_width"] == 32
            assert meta["transitive_ret"] is True
            assert meta["filtered_unlinked_call_sites"] == 2
            assert meta["transitive_dead_callers"] == 1
        with tempfile.TemporaryDirectory() as td:
            meta = canonicalize.canonicalize_one_pair(
                types.SimpleNamespace(), matched,
                os.path.join(td, "pair"), demanded_info=None)
            assert meta["demanded_ret"] is None
            assert meta["demanded_width"] is None
            assert meta["transitive_ret"] is None
            assert meta["filtered_unlinked_call_sites"] is None
            assert meta["transitive_dead_callers"] is None
    finally:
        canonicalize.generate_gt_ll = orig


# --- v2d: escaping stack-frame slot splitting / slice alignment --------

def test_split_stack_slots_forget_created_slice_and_unknown_escape_bugfix() -> None:
    gt = """
%struct.Src_to_dest = type { i64, i64, ptr }
declare ptr @hash_remove(ptr, ptr)
declare void @src_to_dest_free(ptr)
define void @forget_created(i64 %a, i64 %b) {
  %s = alloca %struct.Src_to_dest, align 8
  %f0 = getelementptr inbounds nuw %struct.Src_to_dest, ptr %s, i32 0, i32 0
  store i64 %a, ptr %f0, align 8
  %f1 = getelementptr inbounds nuw %struct.Src_to_dest, ptr %s, i32 0, i32 1
  store i64 %b, ptr %f1, align 8
  %f2 = getelementptr inbounds nuw %struct.Src_to_dest, ptr %s, i32 0, i32 2
  store ptr null, ptr %f2, align 8
  %r = call ptr @hash_remove(ptr null, ptr %s)
  call void @src_to_dest_free(ptr %r)
  ret void
}
"""
    target = """
declare ptr @hash_remove(ptr, ptr)
declare void @src_to_dest_free(ptr)
declare void @llvm.lifetime.start.p0(ptr)
declare void @llvm.lifetime.end.p0(ptr)
define void @forget_created(i64 %a, i64 %b) {
entry:
  %notdec_stack.native = alloca [56 x i8], align 16
  call void @llvm.lifetime.start.p0(ptr nonnull %notdec_stack.native)
  %p48 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 48
  %p40 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 40
  %p32 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 32
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p24 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 24
  store i64 0, ptr %p48, align 1
  store i64 %a, ptr %p40, align 1
  store i64 %b, ptr %p32, align 1
  store i64 %a, ptr %p8, align 1
  store i64 %b, ptr %p16, align 1
  store i64 0, ptr %p24, align 1
  %r = call ptr @hash_remove(ptr null, ptr nonnull %p8)
  %ri = ptrtoint ptr %r to i64
  store i64 %ri, ptr %notdec_stack.native, align 1
  %eq = icmp eq ptr %r, null
  br i1 %eq, label %exit, label %free
free:
  call void @src_to_dest_free(ptr nonnull %r)
  br label %exit
exit:
  call void @llvm.lifetime.end.p0(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "forget_created", gt)
    assert st.get("escaping_slices") == 1, st
    assert st.get("slots_split") == 5, st
    assert re.search(r"alloca \[24 x i8\], align 8\b", out), out
    assert "[56 x i8]" not in out, out
    # +16/+24 field initialization stores must survive the slice.
    assert len(re.findall(r"store i64", out)) == 3, out
    assert re.search(r"%p16 = getelementptr.*i64 8\b", out), out
    assert re.search(r"%p24 = getelementptr.*i64 16\b", out), out
    assert re.search(r"call ptr @hash_remove\(ptr null, ptr nonnull %\S+\)", out), out
    # Without the GT oracle, route A is off and the unknown-length
    # escape at +8 must also prevent standalone slot splitting from
    # deleting the +16/+24 initializing stores.
    out_nogt, st_nogt = canonicalize.split_nonescaping_stack_slots(
        target, "forget_created", None)
    assert not st_nogt.get("slots_split"), st_nogt
    assert out_nogt == target
    assert "store i64 %b, ptr %p16, align 1" in out_nogt
    assert "store i64 0, ptr %p24, align 1" in out_nogt


def test_split_stack_slots_gid_to_str_slice_alignment() -> None:
    gt = """
declare ptr @umaxtostr(i64, ptr)
declare ptr @xstrdup(ptr)
define ptr @gid_to_str(i32 %0) {
  %buf = alloca [21 x i8], align 16
  %w = zext i32 %0 to i64
  %p = getelementptr inbounds [21 x i8], ptr %buf, i64 0, i64 0
  %r = call ptr @umaxtostr(i64 %w, ptr %p)
  %r2 = call ptr @xstrdup(ptr %r)
  ret ptr %r2
}
"""
    target = """
declare ptr @umaxtostr(i64, ptr)
declare ptr @xstrdup(ptr)
declare void @llvm.lifetime.start.p0(ptr)
declare void @llvm.lifetime.end.p0(ptr)
define ptr @gid_to_str(i32 %a) {
entry:
  %notdec_stack.native = alloca [40 x i8], align 16
  call void @llvm.lifetime.start.p0(ptr nonnull %notdec_stack.native)
  %p32 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 32
  %p28 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 28
  store i64 0, ptr %p32, align 1
  store i32 %a, ptr %p28, align 1
  %w = zext i32 %a to i64
  %r = call ptr @umaxtostr(i64 %w, ptr nonnull %notdec_stack.native)
  %r2 = call ptr @xstrdup(ptr %r)
  call void @llvm.lifetime.end.p0(ptr nonnull %notdec_stack.native)
  ret ptr %r2
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "gid_to_str", gt)
    assert st.get("escaping_slices") == 1, st
    assert st.get("slots_split") == 3, st
    assert re.search(r"alloca \[21 x i8\], align 16\b", out), out
    assert "[40 x i8]" not in out, out
    assert not re.search(r"^\s*store\b", out, re.M), out
    assert re.search(
        r"call ptr @umaxtostr\(i64 %w, ptr nonnull %\S+\)", out), out


def test_split_stack_slots_negative_multi_offset_and_known_escape() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 16
  call void @ext(ptr %buf)
  ret void
}
"""
    multi_escape = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [48 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  store i64 0, ptr %notdec_stack.native, align 1
  store i64 0, ptr %p16, align 1
  call void @ext(ptr nonnull %notdec_stack.native)
  call void @ext(ptr nonnull %p16)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        multi_escape, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == multi_escape
    known_outside = """
declare void @ext(ptr)
declare void @memcpy(ptr, ptr, i64)
define void @f() {
  %notdec_stack.native = alloca [48 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p24 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 24
  store i64 0, ptr %p16, align 1
  call void @ext(ptr nonnull %notdec_stack.native)
  call void @memcpy(ptr %p24, ptr %notdec_stack.native, i64 8)
  ret void
}
"""
    out2, st2 = canonicalize.split_nonescaping_stack_slots(
        known_outside, "f", gt)
    assert not st2.get("escaping_slices"), st2
    assert "[48 x i8]" in out2


def test_split_stack_slots_negative_crossing_and_oob() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [24 x i8], align 8
  call void @ext(ptr %buf)
  ret void
}
"""
    crossing = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [56 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p28 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 28
  store i64 0, ptr %p8, align 1
  store i64 0, ptr %p28, align 1
  call void @ext(ptr nonnull %p8)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(crossing, "f", gt)
    assert not st.get("escaping_slices"), st
    assert out == crossing
    oob = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [48 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p44 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 44
  store i64 0, ptr %p8, align 1
  store i64 0, ptr %p44, align 1
  call void @ext(ptr nonnull %p8)
  ret void
}
"""
    out2, st2 = canonicalize.split_nonescaping_stack_slots(oob, "f", gt)
    assert not st2.get("escaping_slices"), st2
    assert out2 == oob


def test_split_stack_slots_negative_dynamic_gep() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [21 x i8], align 16
  call void @ext(ptr %buf)
  ret void
}
"""
    target = """
declare void @ext(ptr)
define void @f(i32 %a, i64 %idx) {
  %notdec_stack.native = alloca [40 x i8], align 16
  %p = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 %idx
  store i32 %a, ptr %p, align 1
  call void @ext(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == target


def test_split_stack_slots_negative_gt_oracle_and_frame_size() -> None:
    target = """
declare void @ext(ptr)
define void @f(i64 %a) {
  %notdec_stack.native = alloca [40 x i8], align 16
  %p20 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 20
  store i32 0, ptr %p20, align 1
  call void @ext(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    gt_two_escaped = """
declare void @ext(ptr)
define void @f() {
  %a = alloca [8 x i8], align 8
  %b = alloca [16 x i8], align 8
  call void @ext(ptr %a)
  call void @ext(ptr %b)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "f", gt_two_escaped)
    assert not st.get("escaping_slices"), st
    assert out == target
    gt_no_escape = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [8 x i8], align 8
  store i8 0, ptr %buf, align 1
  ret void
}
"""
    out2, st2 = canonicalize.split_nonescaping_stack_slots(
        target, "f", gt_no_escape)
    assert not st2.get("escaping_slices"), st2
    assert out2 == target
    gt_too_large = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [48 x i8], align 8
  call void @ext(ptr %buf)
  ret void
}
"""
    small_target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [40 x i8], align 16
  call void @ext(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    out3, st3 = canonicalize.split_nonescaping_stack_slots(
        small_target, "f", gt_too_large)
    assert not st3.get("escaping_slices"), st3
    assert "[48 x i8]" not in out3
    assert "[40 x i8]" in out3


def test_split_stack_slots_load_slice_positive() -> None:
    gt = """
declare void @ext(ptr)
define i64 @f() {
  %buf = alloca [16 x i8], align 8
  store i64 42, ptr %buf, align 8
  call void @ext(ptr %buf)
  %v = load i64, ptr %buf, align 8
  ret i64 %v
}
"""
    target = """
declare void @ext(ptr)
define i64 @f() {
  %notdec_stack.native = alloca [24 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  store i64 42, ptr %p8, align 1
  call void @ext(ptr nonnull %p8)
  %v = load i64, ptr %p8, align 8
  ret i64 %v
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "f", gt)
    assert st.get("escaping_slices") == 1, st
    assert st.get("slots_split") == 1, st
    assert re.search(r"alloca \[16 x i8\], align 8\b", out), out
    assert "[24 x i8]" not in out, out
    assert re.search(r"store i64 42, ptr %\S+slice, align 1", out), out
    assert re.search(r"%v = load i64, ptr %\S+slice, align 8", out), out
    assert re.search(
        r"call void @ext\(ptr nonnull %\S+slice\)", out), out


def test_split_stack_slots_loop_carried_phi_gep_terminates() -> None:
    gt = """
declare void @memcpy(ptr, ptr, i64)
@g = external global [8 x i8]
define void @f() {
  %buf = alloca [64 x i8], align 16
  call void @memcpy(ptr %buf, ptr @g, i64 8)
  ret void
}
"""
    target = """
declare void @memcpy(ptr, ptr, i64)
@g = external global [8 x i8]
define void @f(i64 %n) {
entry:
  %notdec_stack.native = alloca [64 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  store i64 0, ptr %p8, align 1
  call void @memcpy(ptr nonnull %notdec_stack.native, ptr @g, i64 8)
  br label %loop
loop:
  %i = phi i64 [ 0, %entry ], [ %i.next, %loop ]
  %p = phi ptr [ %notdec_stack.native, %entry ], [ %p.next, %loop ]
  %p.next = getelementptr i8, ptr %p, i64 8
  store i64 %i, ptr %p, align 1
  %i.next = add i64 %i, 1
  %cond = icmp ult i64 %i.next, %n
  br i1 %cond, label %loop, label %exit
exit:
  ret void
}
"""
    t0 = time.monotonic()
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "f", gt)
    elapsed = time.monotonic() - t0
    # The loop-carried phi <-> gep(+8) recurrence is a dynamic array
    # walk over the frame: mark the root dynamic, keep the frame as-is.
    assert elapsed < 2.0, elapsed
    assert st.get("allocas_seen") == 1, st
    assert not st.get("slots_split"), st
    assert not st.get("escaping_slices"), st
    assert out == target, out
    # Same recurrence without a GT oracle must also terminate and stay
    # untouched instead of splitting %p8's slot.
    t0 = time.monotonic()
    out2, st2 = canonicalize.split_nonescaping_stack_slots(
        target, "f", None)
    elapsed2 = time.monotonic() - t0
    assert elapsed2 < 2.0, elapsed2
    assert not st2.get("slots_split"), st2
    assert out2 == target, out2
    # Control: the same function without the loop-carried recurrence
    # still splits the non-escaping %p8 slot as before.
    control = """
declare void @memcpy(ptr, ptr, i64)
@g = external global [8 x i8]
define void @f(i64 %n) {
entry:
  %notdec_stack.native = alloca [64 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  store i64 0, ptr %p8, align 1
  call void @memcpy(ptr nonnull %notdec_stack.native, ptr @g, i64 8)
  ret void
}
"""
    out_ctl, st_ctl = canonicalize.split_nonescaping_stack_slots(
        control, "f", None)
    assert st_ctl.get("slots_split") == 1, st_ctl
    assert out_ctl != control, out_ctl


def test_split_stack_slots_finite_phi_branch_merge_still_splits() -> None:
    target = """
declare void @memcpy(ptr, ptr, i64)
@g = external global [8 x i8]
define void @f(i1 %cond) {
entry:
  %notdec_stack.native = alloca [32 x i8], align 16
  %p0 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 0
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  store i64 42, ptr %p16, align 1
  call void @memcpy(ptr nonnull %notdec_stack.native, ptr @g, i64 8)
  br i1 %cond, label %b1, label %b2
b1:
  br label %merge
b2:
  br label %merge
merge:
  %phi = phi ptr [ %p0, %b1 ], [ %p8, %b2 ]
  %pi = ptrtoint ptr %phi to i64
  %v = load i64, ptr %p16, align 1
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "f", None)
    # A non-cyclic phi joining two finite constant-offset GEPs must not
    # mark the root dynamic: the unrelated constant slot still splits.
    assert st.get("slots_split") == 1, st
    assert out != target, out
    assert "[32 x i8]" in out, out
    assert "%notdec_stack.native.slot16" not in out, out
    assert "store i64" not in out, out


def test_split_stack_slots_alias_escape_protection() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 8
  call void @ext(ptr %buf)
  ret void
}
"""
    prefix = """
declare void @ext(ptr)
define void @f(i1 %cond, ptr %alt) {
  %notdec_stack.native = alloca [40 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p32 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 32
  store i64 0, ptr %p16, align 1
  call void @ext(ptr nonnull %p32)
"""
    cases = {
        "bitcast": """
  %b = bitcast ptr %p16 to ptr
  call void @ext(ptr %b)
  ret void
}
""",
        "select": """
  %s = select i1 %cond, ptr %p16, ptr %alt
  call void @ext(ptr %s)
  ret void
}
""",
        "freeze": """
  %fz = freeze ptr %p16
  call void @ext(ptr %fz)
  ret void
}
""",
        "insert_extract": """
  %agg = insertvalue { ptr } undef, ptr %p16, 0
  %ep = extractvalue { ptr } %agg, 0
  call void @ext(ptr %ep)
  ret void
}
""",
        "ptrtoint_inttoptr": """
  %pi = ptrtoint ptr %p16 to i64
  %ip = inttoptr i64 %pi to ptr
  call void @ext(ptr %ip)
  ret void
}
""",
    }
    for name, tail in cases.items():
        target = prefix + tail
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "f", None)
        assert not st.get("slots_split"), (name, st)
        assert out == target, (name, out)
    # phi alias through a join block.
    phi_target = """
declare void @ext(ptr)
define void @f(i1 %cond) {
entry:
  %notdec_stack.native = alloca [40 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p32 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 32
  store i64 0, ptr %p16, align 1
  call void @ext(ptr nonnull %p32)
  br i1 %cond, label %b1, label %b2
b1:
  br label %merge
b2:
  br label %merge
merge:
  %phi = phi ptr [ %p16, %b1 ], [ %p16, %b2 ]
  call void @ext(ptr nonnull %phi)
  ret void
}
"""
    out_phi, st_phi = canonicalize.split_nonescaping_stack_slots(
        phi_target, "f", None)
    assert not st_phi.get("slots_split"), st_phi
    assert out_phi == phi_target
    assert gt  # keep fixture explicit


def test_split_stack_slots_indirect_and_unknown_escape_protection() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 8
  call void @ext(ptr %buf)
  ret void
}
"""
    base = """
declare void @ext(ptr)
define void @f(@PARAMS@) {
  %notdec_stack.native = alloca [40 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p32 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 32
  store i64 0, ptr %p16, align 1
  call void @ext(ptr nonnull %p32)
@TAIL@
  ret void
}
"""
    cases = [
        ("ptr %fp", "  call void %fp(ptr %p16)"),
        ("", '  call void asm sideeffect "", "r"(ptr %p16)'),
        ("", "  %old = atomicrmw add ptr %p16, i64 1 seq_cst"),
        ("", "  %old = cmpxchg ptr %p16, i64 0, i64 1 seq_cst"),
    ]
    for params, tail in cases:
        target = base.replace("@PARAMS@", params).replace("@TAIL@", tail)
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "f", None)
        assert not st.get("slots_split"), (tail, st)
        assert out == target, (tail, out)
    # Two escaping target frame roots sharing one single-escape GT oracle
    # must not both be sliced with the same GT alloca description.
    two_roots = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.a = alloca [24 x i8], align 16
  %pa8 = getelementptr inbounds nuw i8, ptr %notdec_stack.a, i64 8
  store i64 0, ptr %pa8, align 1
  call void @ext(ptr nonnull %pa8)
  %notdec_stack.b = alloca [24 x i8], align 16
  %pb8 = getelementptr inbounds nuw i8, ptr %notdec_stack.b, i64 8
  store i64 0, ptr %pb8, align 1
  call void @ext(ptr nonnull %pb8)
  ret void
}
"""
    out2, st2 = canonicalize.split_nonescaping_stack_slots(
        two_roots, "f", gt)
    assert not st2.get("escaping_slices"), st2
    assert not st2.get("slots_split"), st2
    assert out2 == two_roots


def test_parse_gt_escaped_alloca_nonzero_offset_and_alias_reject() -> None:
    def gt(body: str) -> str:
        return "declare void @ext(ptr)\n" + body
    zero_gep = gt("""
define void @f() {
  %buf = alloca [16 x i8], align 8
  %p = getelementptr inbounds i8, ptr %buf, i64 0
  call void @ext(ptr %p)
  ret void
}
""")
    spec = canonicalize._parse_gt_escaped_alloca(zero_gep, "f")
    assert spec == {"root": "%buf", "type": "[16 x i8]",
                    "size": 16, "align": 8}, spec
    bitcast = gt("""
define void @f() {
  %buf = alloca [16 x i8], align 8
  %b = bitcast ptr %buf to ptr
  call void @ext(ptr %b)
  ret void
}
""")
    assert canonicalize._parse_gt_escaped_alloca(bitcast, "f") is not None
    nonzero = gt("""
define void @f() {
  %buf = alloca [16 x i8], align 8
  %p = getelementptr inbounds i8, ptr %buf, i64 4
  call void @ext(ptr %p)
  ret void
}
""")
    assert canonicalize._parse_gt_escaped_alloca(nonzero, "f") is None
    multi_offset = gt("""
define void @f() {
  %buf = alloca [16 x i8], align 8
  %p = getelementptr inbounds i8, ptr %buf, i64 4
  call void @ext(ptr %buf)
  call void @ext(ptr %p)
  ret void
}
""")
    assert canonicalize._parse_gt_escaped_alloca(multi_offset, "f") is None


def test_parse_gt_escaped_alloca_conservative_escape_and_special_alloca() -> None:
    def wrap(body: str, sig: str = "define void @f()") -> str:
        return ("declare void @ext(ptr)\n" + sig + " {\n" + body + "\n}\n")
    multi_insertvalue = (
        "declare void @ext(ptr)\n"
        "define void @f() {\n"
        "  %a = alloca [8 x i8], align 8\n"
        "  %b = alloca [16 x i8], align 8\n"
        "  %agg = insertvalue { ptr } undef, ptr %b, 0\n"
        "  call void @ext(ptr %a)\n"
        "  ret void\n"
        "}\n")
    assert canonicalize._parse_gt_escaped_alloca(
        multi_insertvalue, "f") is None
    rejects = [
        wrap("  %buf = alloca [16 x i8], align 8\n"
             "  %agg = insertvalue { ptr } undef, ptr %buf, 0\n"
             "  ret void"),
        wrap("  %buf = alloca [16 x i8], align 8\n"
             "  call void %fp(ptr %buf)\n"
             "  ret void", "define void @f(ptr %fp)"),
        wrap("  %buf = alloca [16 x i8], align 8\n"
             '  call void asm sideeffect "", "r"(ptr %buf)\n'
             "  ret void"),
        wrap("  %buf = alloca [16 x i8], align 8\n"
             "  callbr void asm sideeffect \"\", \"r\"(ptr %buf)\n"
             "  ret void"),
        wrap("  %buf = alloca [16 x i8], align 8\n"
             "  %old = atomicrmw add ptr %buf, i64 1 seq_cst\n"
             "  ret void"),
        wrap("  %buf = alloca [16 x i8], align 8\n"
             "  %old = cmpxchg ptr %buf, i64 0, i64 1 seq_cst\n"
             "  ret void"),
        wrap("  %buf = alloca [16 x i8], align 8\n"
             "  %x = ptrtoint ptr %buf to i64\n"
             "  ret void"),
        wrap("  %buf = alloca i32, inalloca, align 4\n"
             "  call void @ext(ptr %buf)\n"
             "  ret void"),
        wrap("  %buf = alloca ptr, swifterror, align 8\n"
             "  call void @ext(ptr %buf)\n"
             "  ret void"),
        wrap("  %buf = alloca i32, addrspace(1), align 4\n"
             "  call void @ext(ptr %buf)\n"
             "  ret void"),
    ]
    for text in rejects:
        assert canonicalize._parse_gt_escaped_alloca(text, "f") is None, text


def test_parse_gt_escaped_alloca_default_align_and_target_align_guard() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [21 x i8]
  call void @ext(ptr %buf)
  ret void
}
"""
    spec = canonicalize._parse_gt_escaped_alloca(gt, "f")
    assert spec == {"root": "%buf", "type": "[21 x i8]",
                    "size": 21, "align": 1}, spec
    gt_i32 = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca i32
  call void @ext(ptr %buf)
  ret void
}
"""
    spec2 = canonicalize._parse_gt_escaped_alloca(gt_i32, "f")
    assert spec2 is not None and spec2["align"] == 4, spec2
    target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [29 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  call void @ext(ptr nonnull %p8)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert st.get("escaping_slices") == 1, st
    assert re.search(r"alloca \[21 x i8\], align 1\b", out), out
    assert "[29 x i8]" not in out
    bad_align_target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [29 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  store i64 0, ptr %p8, align 8
  call void @ext(ptr nonnull %p8)
  ret void
}
"""
    out2, st2 = canonicalize.split_nonescaping_stack_slots(
        bad_align_target, "f", gt)
    assert not st2.get("escaping_slices"), st2
    assert out2 == bad_align_target


def test_type_size_and_default_int_align() -> None:
    assert canonicalize._default_int_align(8) == 1
    assert canonicalize._default_int_align(16) == 2
    assert canonicalize._default_int_align(24) == 4
    assert canonicalize._default_int_align(32) == 4
    assert canonicalize._default_int_align(64) == 8
    assert canonicalize._default_int_align(128) == 8
    assert canonicalize._default_int_align(256) == 8
    assert canonicalize._llvm_type_size_align("i128", {}) == (16, 8)
    assert canonicalize._llvm_type_size_align("i256", {}) == (32, 8)
    assert canonicalize._llvm_type_size_align(
        "i128", {}, int_aligns={128: 16}) == (16, 16)
    assert canonicalize._llvm_type_size_align("<4 x i32>", {}) is None
    assert canonicalize._type_byte_size("<4 x i32>") is None
    gt_vec = """
declare void @ext(ptr)
define void @f() {
  %v = alloca <4 x i32>, align 16
  call void @ext(ptr %v)
  ret void
}
"""
    assert canonicalize._parse_gt_escaped_alloca(gt_vec, "f") is None


def test_plan_escaping_slice_outside_overlap_and_align() -> None:
    def plan_for(body_lines, root, n, s, g, galign):
        root_idx = next(
            i for i, l in enumerate(body_lines)
            if f"alloca [{n} x i8]" in l)
        ainfo = {"idx": root_idx, "size": n, "indent": "  "}
        geps = {}
        for i, l in enumerate(body_lines):
            if "getelementptr" not in l:
                continue
            tok = l.split("=")[0].strip()
            off = int(re.search(r"i64\s+(-?\d+)", l).group(1))
            geps[tok] = {"base": root, "offset": off, "idx": i}

        def resolve(tok):
            if tok == root:
                return (root, 0)
            g = geps.get(tok)
            return (root, g["offset"]) if g else None
        return canonicalize._plan_escaping_slice(
            body_lines, root, ainfo, geps, resolve, set(), set(), {},
            {root: [s]}, {"size": g, "align": galign}, set(), False)

    overlap_body = [
        "define void @f() {",
        "  %root = alloca [64 x i8], align 16",
        "  %p0 = getelementptr inbounds nuw i8, ptr %root, i64 0",
        "  %p4 = getelementptr inbounds nuw i8, ptr %root, i64 4",
        "  %p16 = getelementptr inbounds nuw i8, ptr %root, i64 16",
        "  store i64 0, ptr %p0, align 1",
        "  store i32 0, ptr %p4, align 1",
        "  call void @ext(ptr nonnull %p16)",
        "  ret void",
        "}",
    ]
    assert plan_for(overlap_body, "%root", 64, 16, 16, 8) is None
    align_body = [
        "define void @f() {",
        "  %root = alloca [64 x i8], align 16",
        "  %p0 = getelementptr inbounds nuw i8, ptr %root, i64 0",
        "  %p8 = getelementptr inbounds nuw i8, ptr %root, i64 8",
        "  %p16 = getelementptr inbounds nuw i8, ptr %root, i64 16",
        "  %p40 = getelementptr inbounds nuw i8, ptr %root, i64 40",
        "  store i64 0, ptr %p0, align 16",
        "  store i32 0, ptr %p8, align 3",
        "  store i64 0, ptr %p40, align 1",
        "  call void @ext(ptr nonnull %p16)",
        "  ret void",
        "}",
    ]
    plan = plan_for(align_body, "%root", 64, 16, 16, 8)
    assert plan is not None
    assert plan["replacements"][1] == (
        "  %root.slice = alloca [16 x i8], align 8")
    assert plan["insertions"][1] == [
        "  %root.slot0 = alloca i64, align 16",
        "  %root.slot8 = alloca i32, align 4",
        "  %root.slot40 = alloca i64, align 8",
    ], plan["insertions"]


def test_split_stack_slots_nusw_nuw_gep() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 8
  call void @ext(ptr %buf)
  ret void
}
"""
    target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [32 x i8], align 16
  %p8 = getelementptr nusw nuw i8, ptr %notdec_stack.native, i64 8 ; c
  store i64 0, ptr %p8, align 1
  call void @ext(ptr nonnull %p8)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert st.get("escaping_slices") == 1, st
    assert re.search(r"alloca \[16 x i8\], align 8\b", out), out
    assert "[32 x i8]" not in out, out


def test_split_stack_slots_quotearg_char_mem_shaped_align_raise() -> None:
    gt = """
%struct.quoting_options = type { i32, i32, [8 x i32], ptr, ptr }
@default_quoting_options = external global %struct.quoting_options, align 8
declare i32 @set_char_quoting(ptr, i8, i1)
declare ptr @quotearg_n_options(i32, ptr, i64, ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
define ptr @quotearg_char_mem(ptr %0, i64 %1, i8 %2) {
  %4 = alloca %struct.quoting_options, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr %4, ptr @default_quoting_options, i64 56, i1 false)
  %5 = call i32 @set_char_quoting(ptr %4, i8 %2, i1 -1)
  %6 = call ptr @quotearg_n_options(i32 0, ptr %0, i64 %1, ptr %4)
  ret ptr %6
}
"""
    target = """
declare i32 @set_char_quoting(ptr, i8, i1)
declare ptr @quotearg_n_options(i32, ptr, i64, ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
declare void @llvm.lifetime.start.p0(ptr)
declare void @llvm.lifetime.end.p0(ptr)
@default_quoting_options = external global [56 x i8], align 8
define ptr @quotearg_char_mem(ptr %gt_arg0, i64 %gt_arg1, i8 %gt_arg2) {
entry:
  %notdec_stack.native = alloca [88 x i8], align 16
  call void @llvm.lifetime.start.p0(ptr nonnull %notdec_stack.native)
  %p80 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 80
  %p72 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 72
  %p64 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 64
  %p63 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 63
  store i64 0, ptr %p80, align 1
  store ptr %gt_arg0, ptr %p72, align 1
  store i64 %gt_arg1, ptr %p64, align 1
  store i8 %gt_arg2, ptr %p63, align 1
  call void @llvm.memcpy.p0.p0.i64(ptr noundef nonnull align 16 dereferenceable(56) %notdec_stack.native, ptr noundef nonnull align 8 dereferenceable(56) @default_quoting_options, i64 56, i1 false)
  %r = call i32 @set_char_quoting(ptr nonnull %notdec_stack.native, i8 %gt_arg2, i1 true)
  %a0 = load ptr, ptr %p72, align 1
  %a1 = load i64, ptr %p64, align 1
  %q = call ptr @quotearg_n_options(i32 0, ptr %a0, i64 %a1, ptr nonnull %notdec_stack.native)
  call void @llvm.lifetime.end.p0(ptr nonnull %notdec_stack.native)
  ret ptr %q
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "quotearg_char_mem", gt)
    assert st.get("escaping_slices") == 1, st
    assert st.get("slots_split") == 5, st
    assert re.search(r"alloca \[56 x i8\], align 16\b", out), out
    assert "[88 x i8]" not in out, out
    assert re.search(
        r"call void @llvm\.memcpy\.p0\.p0\.i64\(ptr noundef nonnull "
        r"align 16 dereferenceable\(56\) %\S+slice,", out), out
    assert re.search(
        r"call i32 @set_char_quoting\(ptr nonnull %\S+slice, "
        r"i8 %gt_arg2, i1 true\)", out), out
    assert re.search(
        r"call ptr @quotearg_n_options\(i32 0, ptr %gt_arg0, "
        r"i64 %gt_arg1, ptr nonnull %\S+slice\)", out), out


def test_split_stack_slots_quotearg_like_align_negative_guards() -> None:
    gt = """
%struct.quoting_options = type { i32, i32, [8 x i32], ptr, ptr }
@default_quoting_options = external global %struct.quoting_options, align 8
declare i32 @set_char_quoting(ptr, i8, i1)
declare ptr @quotearg_n_options(i32, ptr, i64, ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
define ptr @quotearg_char_mem(ptr %0, i64 %1, i8 %2) {
  %4 = alloca %struct.quoting_options, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr %4, ptr @default_quoting_options, i64 56, i1 false)
  %5 = call i32 @set_char_quoting(ptr %4, i8 %2, i1 -1)
  %6 = call ptr @quotearg_n_options(i32 0, ptr %0, i64 %1, ptr %4)
  ret ptr %6
}
"""
    base = """
declare i32 @set_char_quoting(ptr, i8, i1)
declare ptr @quotearg_n_options(i32, ptr, i64, ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
@default_quoting_options = external global [56 x i8], align 8
define ptr @quotearg_char_mem(ptr %gt_arg0, i64 %gt_arg1, i8 %gt_arg2) {
entry:
  %notdec_stack.native = alloca [88 x i8], align 16
  %p80 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 80
  store i64 0, ptr %p80, align 1
@EXTRA@
  call void @llvm.memcpy.p0.p0.i64(ptr noundef nonnull @ATTR@dereferenceable(56) %notdec_stack.native, ptr noundef nonnull align 8 dereferenceable(56) @default_quoting_options, i64 56, i1 false)
  %r = call i32 @set_char_quoting(ptr nonnull %notdec_stack.native, i8 %gt_arg2, i1 true)
  %q = call ptr @quotearg_n_options(i32 0, ptr %gt_arg0, i64 %gt_arg1, ptr nonnull %notdec_stack.native)
  ret ptr %q
}
"""
    bad_align_cases = [
        # Non-power-of-two alignment assertion on an inside-slice arg.
        base.replace("@ATTR@", "align 3 ").replace("@EXTRA@", ""),
        # Inside-slice store alignment unsupported by GT/call alignment.
        base.replace("@ATTR@", "").replace(
            "@EXTRA@",
            "  store i64 0, ptr %notdec_stack.native, align 32"),
        # Alignment raise must not bypass the slice-crossing guard.
        base.replace("@ATTR@", "align 16 ").replace(
            "@EXTRA@",
            "  %p52 = getelementptr inbounds nuw i8, ptr "
            "%notdec_stack.native, i64 52\n"
            "  store i64 0, ptr %p52, align 1"),
    ]
    for target in bad_align_cases:
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "quotearg_char_mem", gt)
        assert not st.get("escaping_slices"), st
        assert not st.get("slots_split"), st
        assert out == target


def test_split_stack_slots_alignment_counterexamples_a_b_c_d() -> None:
    def assert_rejected(target: str, gt: str) -> None:
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "f", gt)
        assert not st.get("escaping_slices"), st
        assert not st.get("slots_split"), st
        assert out == target

    gt_align8 = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 8
  call void @ext(ptr %buf)
  ret void
}
"""
    # Counterexample A: root align 8, S=0, memcpy argument asserts
    # align 16 > root_align -> reject (must not wash away original UB).
    gt_a = """
declare void @unknown(ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
@src = external global [16 x i8], align 8
define void @f() {
  %buf = alloca [16 x i8], align 8
  call void @llvm.memcpy.p0.p0.i64(ptr %buf, ptr @src, i64 16, i1 false)
  call void @unknown(ptr %buf)
  ret void
}
"""
    target_a = """
declare void @unknown(ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
@src = external global [16 x i8], align 8
define void @f() {
  %notdec_stack.native = alloca [32 x i8], align 8
  call void @llvm.memcpy.p0.p0.i64(ptr noundef nonnull align 16 dereferenceable(16) %notdec_stack.native, ptr noundef nonnull align 8 dereferenceable(16) @src, i64 16, i1 false)
  call void @unknown(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    assert_rejected(target_a, gt_a)

    # Counterexample B: root align 16, S=8, %p8 passed with align 16:
    # a <= root_align holds, but off % a != 0 -> reject.
    target_b = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [32 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  call void @ext(ptr align 16 %p8)
  ret void
}
"""
    assert_rejected(target_b, gt_align8)

    # Counterexample C: root align 16, S=8, %p16 (rel=8) passed to
    # memcpy with align 16: off % 16 == 0 holds, but the rebased
    # offset fails (off - S) % 16 != 0 -> reject.
    gt_c = """
declare void @sink(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 8
  call void @sink(ptr %buf)
  ret void
}
"""
    target_c = """
declare void @sink(ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
@src = external global [16 x i8], align 8
define void @f() {
  %notdec_stack.native = alloca [32 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  call void @sink(ptr %p8)
  call void @llvm.memcpy.p0.p0.i64(ptr noundef nonnull align 16 dereferenceable(8) %p16, ptr noundef nonnull align 8 dereferenceable(8) @src, i64 8, i1 false)
  ret void
}
"""
    assert_rejected(target_c, gt_c)

    # Counterexample D: root align 16, S=0, call argument asserts
    # align 32 (and extreme powers of two) > root_align -> reject.
    for align in (32, 1 << 30, 1 << 63):
        target_d = f"""
declare void @ext(ptr)
define void @f() {{
  %notdec_stack.native = alloca [32 x i8], align 16
  call void @ext(ptr align {align} %notdec_stack.native)
  ret void
}}
"""
        assert_rejected(target_d, gt_align8)

    # Missing or non-power-of-two alloca align is conservatively 1.
    target_no_align = """
declare void @unknown(ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
@src = external global [16 x i8], align 8
define void @f() {
  %notdec_stack.native = alloca [32 x i8]
  call void @llvm.memcpy.p0.p0.i64(ptr noundef nonnull align 2 dereferenceable(16) %notdec_stack.native, ptr noundef nonnull align 8 dereferenceable(16) @src, i64 16, i1 false)
  call void @unknown(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    assert_rejected(target_no_align, gt_a)
    target_bad_align = target_no_align.replace(
        "alloca [32 x i8]", "alloca [32 x i8], align 3")
    assert_rejected(target_bad_align, gt_a)


def test_plan_escaping_slice_rejects_store_align_above_root_align() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 16
  call void @ext(ptr %buf)
  ret void
}
"""
    target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [24 x i8], align 8
  store i64 0, ptr %notdec_stack.native, align 16
  call void @ext(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == target


def test_plan_escaping_slice_rejects_store_align_off_misaligned() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 16
  call void @ext(ptr %buf)
  ret void
}
"""
    target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [24 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  store i64 0, ptr %p8, align 16
  call void @ext(ptr nonnull %p8)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == target


def test_plan_escaping_slice_rejects_extreme_align() -> None:
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 16
  call void @ext(ptr %buf)
  ret void
}
"""
    target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [24 x i8], align 4294967296
  call void @ext(ptr align 4294967296 %notdec_stack.native)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == target
    assert "4294967296" in out


def test_plan_escaping_slice_rejects_rebased_store_load_align_misaligned() -> None:
    # GT object size 24 align 16; target root align 16 with an escaped
    # pointer at S=8.  A %p16 access at off=16 satisfies off % 16 == 0
    # but its rebased offset (off - S) = 8 is not 16-byte aligned, so
    # both the store and load alignment guards must reject the slice.
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [24 x i8], align 16
  call void @ext(ptr %buf)
  ret void
}
"""
    targets = {
        "store": """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [32 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  call void @ext(ptr nonnull %p8)
  store i64 0, ptr %p16, align 16
  ret void
}
""",
        "load": """
declare void @ext(ptr)
define i64 @f() {
  %notdec_stack.native = alloca [32 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  call void @ext(ptr nonnull %p8)
  %v = load i64, ptr %p16, align 16
  ret i64 %v
}
""",
    }
    for kind, target in targets.items():
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "f", gt)
        assert not st.get("escaping_slices"), (kind, st)
        assert not st.get("slots_split"), (kind, st)
        assert out == target, (kind, out)


def test_plan_escaping_slice_rejects_gt_initial_align_above_max_slice_align() -> None:
    # GT initial alloca align 8192 exceeds _MAX_SLICE_ALIGN: slice
    # planning must reject it even when the target root has align 8192.
    assert 8192 > canonicalize._MAX_SLICE_ALIGN
    gt = """
declare void @ext(ptr)
define void @f() {
  %buf = alloca [16 x i8], align 8192
  call void @ext(ptr %buf)
  ret void
}
"""
    target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [32 x i8], align 8192
  call void @ext(ptr nonnull %notdec_stack.native)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == target


def test_plan_escaping_slice_ptrtoint_dead_local_store_positive() -> None:
    # careadlinkat-shaped O0 frame: the 1024-byte stack buffer at frame+16
    # escapes through readlink_stk, while
    #   %int80 = ptrtoint ptr %p16 to i64
    # is used only by a non-volatile store into the disjoint non-escaping
    # local spill slot at frame+0.  Route-A slicing must drop the frame to
    # [1024 x i8] and let mem2reg/instcombine delete the dead ptrtoint
    # roundtrip and outside slots.
    gt = """
declare ptr @readlink_stk(i32, ptr, ptr, i64, ptr, ptr, ptr)
define ptr @careadlinkat(i32 %0, ptr %1, ptr %2, i64 %3, ptr %4, ptr %5) {
  %buf = alloca [1024 x i8], align 16
  %p = getelementptr inbounds [1024 x i8], ptr %buf, i64 0, i64 0
  %r = call ptr @readlink_stk(i32 %0, ptr %1, ptr %2, i64 %3, ptr %4, ptr %5, ptr %p)
  ret ptr %r
}
"""
    target = """
declare ptr @readlink_stk(i32, ptr, ptr, i64, ptr, ptr, ptr)
define ptr @careadlinkat(i32 %a, ptr %b, ptr %c, i64 %d, ptr %e, ptr %f) {
entry:
  %notdec_stack.native = alloca [1096 x i8], align 16
  %p1088 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 1088
  %p1084 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 1084
  %p1040 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 1040
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %int80 = ptrtoint ptr %p16 to i64
  store i64 0, ptr %p1088, align 1
  store i32 %a, ptr %p1084, align 1
  store i64 %d, ptr %p1040, align 1
  store i64 %int80, ptr %notdec_stack.native, align 1
  %r = call ptr @readlink_stk(i32 %a, ptr %b, ptr %c, i64 %d, ptr %e, ptr %f, ptr nonnull %p16)
  ret ptr %r
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "careadlinkat", gt)
    assert st.get("escaping_slices") == 1, st
    assert re.search(r"alloca \[1024 x i8\], align 16\b", out), out
    assert "[1096 x i8]" not in out, out
    assert re.search(
        r"call ptr @readlink_stk\(i32 %a, ptr %b, ptr %c, i64 %d, "
        r"ptr %e, ptr %f, ptr nonnull %\S+slice\)", out), out
    assert "ptrtoint" not in out, out
    assert not re.search(r"^\s*store\b", out, re.M), out
    ok, msg = canonicalize.verify_text(out)
    assert ok, msg


def test_plan_escaping_slice_ptrtoint_negative_guards() -> None:
    gt = """
declare ptr @readlink_stk(i32, ptr, ptr, i64, ptr, ptr, ptr)
define ptr @careadlinkat(i32 %0, ptr %1, ptr %2, i64 %3, ptr %4, ptr %5) {
  %buf = alloca [1024 x i8], align 16
  %p = getelementptr inbounds [1024 x i8], ptr %buf, i64 0, i64 0
  %r = call ptr @readlink_stk(i32 %0, ptr %1, ptr %2, i64 %3, ptr %4, ptr %5, ptr %p)
  ret ptr %r
}
"""
    base = """
declare ptr @readlink_stk(i32, ptr, ptr, i64, ptr, ptr, ptr)
declare void @sink(i64)
declare void @ext(ptr)
@g = external global i64
define ptr @careadlinkat(i32 %a, ptr %b, ptr %c, i64 %d, ptr %e, ptr %f) {
entry:
  %notdec_stack.native = alloca [1096 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %int80 = ptrtoint ptr %p16 to i64
@USE@
  %r = call ptr @readlink_stk(i32 %a, ptr %b, ptr %c, i64 %d, ptr %e, ptr %f, ptr nonnull %p16)
  ret ptr %r
}
"""
    bad_uses = {
        "call": "  call void @sink(i64 %int80)",
        "store_global": "  store i64 %int80, ptr @g, align 1",
        "add": "  %bad = add i64 %int80, 1",
        "icmp": "  %bad = icmp eq i64 %int80, 0",
        "inttoptr": "  %bad = inttoptr i64 %int80 to ptr",
        "select": "  %bad = select i1 true, i64 %int80, i64 0",
        "store_inside_slice": "  store i64 %int80, ptr %p16, align 1",
        "volatile_store": (
            "  store volatile i64 %int80, ptr %notdec_stack.native, align 1"),
        "atomic_store": (
            "  store atomic i64 %int80, ptr %notdec_stack.native seq_cst, "
            "align 1"),
        "store_and_call": (
            "  store i64 %int80, ptr %notdec_stack.native, align 1\n"
            "  call void @sink(i64 %int80)"),
        "slot_load_then_call": (
            "  store i64 %int80, ptr %notdec_stack.native, align 1\n"
            "  %v = load i64, ptr %notdec_stack.native, align 1\n"
            "  call void @sink(i64 %v)"),
    }
    for name, use in bad_uses.items():
        target = base.replace("@USE@", use)
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "careadlinkat", gt)
        assert not st.get("escaping_slices"), (name, st)
        assert not st.get("slots_split"), (name, st)
        assert out == target, (name, out)
    # Direct return of the ptrtoint result: GT still escapes one 1024B
    # local alloca through the call, so only the ptrtoint-use guard can
    # reject slicing.
    gt_ret = """
declare void @ext(ptr)
define i64 @f() {
  %buf = alloca [1024 x i8], align 16
  call void @ext(ptr %buf)
  ret i64 0
}
"""
    target_ret = """
declare void @ext(ptr)
define i64 @f() {
  %notdec_stack.native = alloca [1096 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %int80 = ptrtoint ptr %p16 to i64
  call void @ext(ptr nonnull %p16)
  ret i64 %int80
}
"""
    out_ret, st_ret = canonicalize.split_nonescaping_stack_slots(
        target_ret, "f", gt_ret)
    assert not st_ret.get("escaping_slices"), st_ret
    assert not st_ret.get("slots_split"), st_ret
    assert out_ret == target_ret, out_ret


def test_split_stack_slots_multi_escaping_slice_distinct_geoms_positive() -> None:
    # O0/stty screen_columns shape: GT escapes two local allocas of
    # different sizes/aligns to two different callees (arg indices 1
    # and 3); the lifted single frame has two non-overlapping escape
    # offsets that map uniquely through (callee, arg_index).
    gt = """
%struct.winsize = type { i16, i16, i16, i16 }
declare i32 @get_win_size(i32, ptr)
declare i32 @xstrtol(ptr, ptr, i32, ptr, ptr)
define i32 @f(ptr %env) {
  %win = alloca %struct.winsize, align 2
  %val = alloca [16 x i8], align 8
  %r = call i32 @get_win_size(i32 1, ptr %win)
  %w = getelementptr inbounds nuw %struct.winsize, ptr %win, i32 0, i32 1
  %cols = load i16, ptr %w, align 2
  %ok = call i32 @xstrtol(ptr %env, ptr null, i32 0, ptr %val, ptr null)
  %v = load i64, ptr %val, align 8
  %v32 = trunc i64 %v to i32
  %c32 = zext i16 %cols to i32
  %t = add i32 %r, %ok
  %t2 = add i32 %t, %v32
  %t3 = add i32 %t2, %c32
  ret i32 %t3
}
"""
    target = """
declare i32 @get_win_size(i32, ptr)
declare i32 @xstrtol(ptr, ptr, i32, ptr, ptr)
define i32 @f(ptr %env) {
  %notdec_stack.native = alloca [48 x i8], align 16
  %p20 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 20
  %p22 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 22
  store i64 0, ptr %notdec_stack.native, align 1
  store i16 0, ptr %p22, align 1
  %r = call i32 @get_win_size(i32 1, ptr nonnull %p20)
  %cols = load i16, ptr %p22, align 1
  %ok = call i32 @xstrtol(ptr %env, ptr null, i32 0, ptr nonnull %notdec_stack.native, ptr null)
  %v = load i64, ptr %notdec_stack.native, align 1
  %v32 = trunc i64 %v to i32
  %c32 = zext i16 %cols to i32
  %t = add i32 %r, %ok
  %t2 = add i32 %t, %v32
  %t3 = add i32 %t2, %c32
  ret i32 %t3
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert st.get("escaping_slices") == 2, st
    assert st.get("slots_split") == 2, st
    assert re.search(r"alloca \[16 x i8\], align 8\b", out), out
    assert re.search(r"alloca \[8 x i8\], align 2\b", out), out
    assert "[48 x i8]" not in out, out
    assert re.search(
        r"call i32 @get_win_size\(i32 1, ptr nonnull %\S+\)", out), out
    assert re.search(
        r"call i32 @xstrtol\(ptr %env, ptr null, i32 0, "
        r"ptr nonnull %\S+, ptr null\)", out), out
    assert re.search(
        r"%p22 = getelementptr inbounds nuw i8, ptr "
        r"%notdec_stack\.native\.slice20, i64 2", out), out


def test_split_stack_slots_multi_escaping_slice_uniform_geometry_positive() -> None:
    # O0/Os touch date_relative shape: GT escapes two same-size/align
    # timespec allocas through one callee at different arg positions;
    # the lifted frame also has an outside frame spill slot.
    gt = """
%struct.timespec = type { i64, i64 }
declare i1 @parse_datetime(ptr, ptr, ptr)
define i64 @f(ptr %s, i64 %a, i64 %b) {
  %out = alloca %struct.timespec, align 8
  %in = alloca %struct.timespec, align 8
  %g0 = getelementptr inbounds nuw %struct.timespec, ptr %in, i32 0, i32 0
  store i64 %a, ptr %g0, align 8
  %g1 = getelementptr inbounds nuw %struct.timespec, ptr %in, i32 0, i32 1
  store i64 %b, ptr %g1, align 8
  %ok = call i1 @parse_datetime(ptr %out, ptr %s, ptr %in)
  %v = load i64, ptr %out, align 8
  %ok64 = zext i1 %ok to i64
  %sum = add i64 %v, %ok64
  ret i64 %sum
}
"""
    target = """
declare i1 @parse_datetime(ptr, ptr, ptr)
define i64 @f(ptr %s, i64 %a, i64 %b) {
  %notdec_stack.native = alloca [56 x i8], align 16
  %p0 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 0
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p24 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 24
  %p32 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 32
  store i64 %a, ptr %p0, align 1
  store i64 %a, ptr %p16, align 1
  store i64 %b, ptr %p24, align 1
  %ok = call i1 @parse_datetime(ptr nonnull %p32, ptr %s, ptr nonnull %p16)
  %v = load i64, ptr %p32, align 1
  %sp = load i64, ptr %p0, align 1
  %ok64 = zext i1 %ok to i64
  %sum = add i64 %v, %sp
  %sum2 = add i64 %sum, %ok64
  ret i64 %sum2
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert st.get("escaping_slices") == 2, st
    assert st.get("slots_split") == 3, st
    assert len(re.findall(r"alloca \[16 x i8\], align 8\b", out)) == 2, out
    assert "[56 x i8]" not in out, out
    assert re.search(
        r"call i1 @parse_datetime\(ptr nonnull %\S+, ptr %s, "
        r"ptr nonnull %\S+\)", out), out


def test_split_stack_slots_multi_escaping_slice_overlap_negative() -> None:
    gt = """
declare void @ext(ptr)
declare void @g(ptr)
define void @f() {
  %a = alloca [8 x i8], align 8
  %b = alloca [16 x i8], align 8
  call void @ext(ptr %a)
  call void @g(ptr %b)
  ret void
}
"""
    target = """
declare void @ext(ptr)
declare void @g(ptr)
define void @f() {
  %notdec_stack.native = alloca [48 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p12 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 12
  store i64 0, ptr %p8, align 1
  store i64 0, ptr %p12, align 1
  call void @ext(ptr nonnull %p8)
  call void @g(ptr nonnull %p12)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == target


def test_split_stack_slots_multi_escaping_slice_crossing_negative() -> None:
    gt = """
declare void @ext(ptr, ptr)
define void @f() {
  %a = alloca [8 x i8], align 8
  %b = alloca [8 x i8], align 8
  call void @ext(ptr %a, ptr %b)
  ret void
}
"""
    base = """
declare void @ext(ptr, ptr)
declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
@src = external global [8 x i8]
define void @f() {
  %notdec_stack.native = alloca [40 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p12 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 12
  store i64 0, ptr %p8, align 1
@EXTRA@
  call void @ext(ptr nonnull %p8, ptr nonnull %p16)
  ret void
}
"""
    crossing_cases = [
        "  %v = load i64, ptr %p12, align 1",
        "  store i64 0, ptr %p12, align 1",
        "  call void @llvm.memcpy.p0.p0.i64(ptr nonnull %p12, "
        "ptr @src, i64 8, i1 false)",
    ]
    for extra in crossing_cases:
        target = base.replace("@EXTRA@", extra)
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "f", gt)
        assert not st.get("escaping_slices"), (extra, st)
        assert not st.get("slots_split"), (extra, st)
        assert out == target, (extra, out)


def test_split_stack_slots_multi_escaping_slice_ambiguous_match_negative() -> None:
    # Two different-size GT objects both escape via the same
    # (callee, arg_index); the lifted offsets have identical features
    # too, so the geometry assignment is ambiguous.
    gt = """
declare void @ext(ptr)
define void @f() {
  %a = alloca [8 x i8], align 8
  %b = alloca [16 x i8], align 8
  call void @ext(ptr %a)
  call void @ext(ptr %b)
  ret void
}
"""
    target = """
declare void @ext(ptr)
define void @f() {
  %notdec_stack.native = alloca [40 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  store i64 0, ptr %notdec_stack.native, align 1
  store i64 0, ptr %p16, align 1
  call void @ext(ptr nonnull %notdec_stack.native)
  call void @ext(ptr nonnull %p16)
  ret void
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(target, "f", gt)
    assert not st.get("escaping_slices"), st
    assert not st.get("slots_split"), st
    assert out == target


def test_split_stack_slots_multi_escaping_slice_alignment_negative() -> None:
    gt = """
declare void @ext(ptr, ptr)
define void @f() {
  %a = alloca [16 x i8], align 16
  %b = alloca [16 x i8], align 16
  call void @ext(ptr %a, ptr %b)
  ret void
}
"""
    # Store alignment 16 exceeds the original frame's align 8.
    root_align_bad = """
declare void @ext(ptr, ptr)
define void @f() {
  %notdec_stack.native = alloca [48 x i8], align 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p24 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 24
  store i64 0, ptr %notdec_stack.native, align 16
  store i64 0, ptr %p24, align 1
  call void @ext(ptr nonnull %notdec_stack.native, ptr nonnull %p16)
  ret void
}
"""
    # off=16 satisfies off % 16 == 0, but the rebased offset
    # (off - S) = 16 - 8 is not 16-byte aligned.
    rebased_misaligned = """
declare void @ext(ptr, ptr)
define void @f() {
  %notdec_stack.native = alloca [48 x i8], align 16
  %p8 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 8
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  %p24 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 24
  store i64 0, ptr %p8, align 1
  store i64 0, ptr %p16, align 16
  call void @ext(ptr nonnull %p8, ptr nonnull %p24)
  ret void
}
"""
    for target in (root_align_bad, rebased_misaligned):
        out, st = canonicalize.split_nonescaping_stack_slots(
            target, "f", gt)
        assert not st.get("escaping_slices"), st
        assert not st.get("slots_split"), st
        assert out == target


def _c1_literal_ctx():
    gt = """
define void @f() {
  ret void
}
"""
    base = 0x20000
    data = b"hello\x00" + b"\x00" * 64
    ctx = make_ctx(gt, level="A", section_data={".rodata": (base, data)})
    # 8192 == address of _init; 21523 == interior of set_mode;
    # 67840 == interior of rpl_fopen.
    ctx.cd.func_name_by_addr[8192] = "_init"
    ctx.cd.func_name_by_addr[21523 - 451] = "set_mode"
    ctx.cd.elf["funcs_by_addr"][21523 - 451] = [{"size": 1000}]
    ctx.cd.func_name_by_addr[67840 - 208] = "rpl_fopen"
    ctx.cd.elf["funcs_by_addr"][67840 - 208] = [{"size": 400}]
    return ctx


def test_c1_integer_immediates_not_symbolized() -> None:
    ctx = _c1_literal_ctx()
    # Authoritative GT integer parameter types never rewrite a literal
    # to ptrtoint.
    assert ctx._transform_arg(
        "i32 67840", "i32", [], gt_typed=True) == ("i32 67840", [])
    assert ctx._transform_arg(
        "i64 21523", "i64", [], gt_typed=True) == ("i64 21523", [])
    assert ctx._transform_arg(
        "i64 8192", "i64", [], gt_typed=True) == ("i64 8192", [])
    assert ctx._transform_arg(
        "i32 65533", "i32", [], gt_typed=True) == ("i32 65533", [])

    # store/select/binop integer positions: function-address coincidence
    # and synthetic .rodata coincidences must stay untouched.
    assert ctx.generic_line("  store i64 8192, ptr %slot, align 1", set()) == \
        "  store i64 8192, ptr %slot, align 1"
    assert ctx.generic_line(
        "  %s = select i1 %c, i64 8192, i64 %x", set()) == \
        "  %s = select i1 %c, i64 8192, i64 %x"
    assert ctx.generic_line(
        "  %y = sub nuw nsw i64 8192, %x", set()) == \
        "  %y = sub nuw nsw i64 8192, %x"

    # A synthetic .rodata integer coincidence (non-string bytes / middle
    # of a string) is not a pointer literal either.
    ro_base = 0x10000
    ro_data = bytearray(b"\x00" * 0x2000)
    ro_data[0x900:0x908] = b"\x8c\x91\xff\xff\x8c\x91\xff\xff"
    ro_data[0xffd:0x1002] = b"tat "
    ro_data[0xff0:0xffd] = b"stat current "
    ctx2 = make_ctx(
        "define void @f() {\n  ret void\n}\n", level="A",
        section_data={".rodata": (ro_base, bytes(ro_data))})
    ctx2.cd.func_name_by_addr[65533] = "dummy_func"
    assert ctx2.generic_line(
        "  store i32 67840, ptr %slot, align 1", set()) == \
        "  store i32 67840, ptr %slot, align 1"
    assert ctx2.generic_line(
        "  store i32 65533, ptr %slot, align 1", set()) == \
        "  store i32 65533, ptr %slot, align 1"
    assert "plain_addr_symbolized" not in ctx2.stats or \
        ctx2.stats["plain_addr_symbolized"] == 0


def test_c1_real_ptr_arg_and_pointer_store_symbolized() -> None:
    gt = """
@msg = private unnamed_addr constant [6 x i8] c"hello\00", align 1
define void @f() {
  ret void
}
"""
    base = 0x20000
    ctx = make_ctx(gt, level="A",
                   section_data={".rodata": (base, b"hello\x00")})
    # Explicit ptr parameter (and unknown/vararg pointer slot) keep the
    # literal -> @global symbolization.
    assert ctx._transform_arg("i64 131072", "ptr", []) == (
        "ptr @msg", [])
    assert ctx._transform_arg("i64 131072", None, []) == (
        "ptr @msg", [])
    # Pointer store still symbolizes a real rodata address.
    out = ctx.generic_line("  store i64 131072, ptr %slot, align 1", set())
    assert "store i64 ptrtoint (ptr @msg to i64), ptr %slot" in out, out

    # Synthetic rodata string literal address also remains symbolized.
    base2 = 0x30000
    ctx2 = make_ctx("define void @f() {\n  ret void\n}\n", level="A",
                    section_data={".rodata": (base2, b"abc\x00")})
    out2 = ctx2.generic_line(
        "  store i64 196608, ptr %slot, align 1", set())
    assert "ptrtoint (ptr @__rodata_30000 to i64)" in out2, out2


def test_c1_stack_split_constant_ptrtoint_no_false_taint() -> None:
    target = """
declare void @_init()
define i64 @f() {
entry:
  %notdec_stack.native = alloca [40 x i8], align 16
  %p16 = getelementptr inbounds nuw i8, ptr %notdec_stack.native, i64 16
  store i64 ptrtoint (ptr @_init to i64), ptr %p16, align 1
  %v = load i64, ptr %p16, align 1
  %p = inttoptr i64 %v to ptr
  ret i64 %v
}
"""
    out, st = canonicalize.split_nonescaping_stack_slots(
        target, "f", None)
    assert st.get("slots_split") == 1, st
    assert "[40 x i8]" not in out, out


def test_c3_named_object_outranks_short_gt_const() -> None:
    base = 0x22000
    obj_addr = base + 0x100
    data = bytearray(b"\x01" * 0x100) + bytearray(b"\x00" * 64)
    gt = """
@.str = private unnamed_addr constant [1 x i8] zeroinitializer, align 1
@.zero2 = private unnamed_addr constant [2 x i8] zeroinitializer, align 1
@quoting_style_vals = external constant [0 x i32], align 4
define void @f() {
  ret void
}
"""
    objects = [{
        "name": "quoting_style_vals",
        "addr": obj_addr,
        "size": 40,
        "section": ".rodata",
        "bind": "GLOBAL",
    }]
    ctx = make_ctx(gt, level="A", objects=objects,
                   section_data={".rodata": (base, bytes(data))})
    # 1-byte zeroinitializer is too short to match by content.
    assert ctx._gt_const_at(obj_addr) == (".zero2", 0)
    # Even a longer byte-content match must not outrank the exact named
    # STT_OBJECT at offset 0.
    res = ctx.resolve_address(obj_addr)
    assert res["name"] == "quoting_style_vals", res
    assert res["kind"] == "global" and res["offset"] == 0, res


def test_b1_unknown_object_does_not_outrank_gt_const() -> None:
    base = 0x24000
    obj_addr = base + 0x40
    data = b"\x7f" * 0x40 + b"hello\x00" + b"\x00" * 32
    gt = """
@.str = private unnamed_addr constant [6 x i8] c"hello\\00", align 1
define void @f() {
  ret void
}
"""
    objects = [{
        "name": "mystery_obj",
        "addr": obj_addr,
        "size": 40,
        "section": ".rodata",
        "bind": "GLOBAL",
    }]
    ctx = make_ctx(gt, level="A", objects=objects,
                   section_data={".rodata": (base, data)})
    # The exact STT_OBJECT name is not a GT/lifted global: it keeps the
    # baseline 70 score, so the byte-matching GT constant (95) wins.
    res = ctx.resolve_address(obj_addr)
    assert res["name"] == ".str", res
    assert res["kind"] == "gt_const" and res["offset"] == 0, res
    ctx.register_for_resolved(res)
    assert ".str" in ctx.needed_globals
    assert "mystery_obj" not in ctx.needed_globals
    assert "external global i64" not in ctx.needed_globals[".str"]
    out = ctx.generic_line(
        f"  store i64 {obj_addr}, ptr %slot, align 1", set())
    assert "ptrtoint (ptr @.str to i64)" in out, out
    assert "mystery_obj" not in out, out
    assert "external global i64" not in out, out


def test_b1_known_gt_or_lifted_global_object_wins_over_gt_const() -> None:
    base = 0x25000
    obj_addr = base + 0x40
    data = b"\x7f" * 0x40 + b"hello\x00" + b"\x00" * 32
    gt = """
@.str = private unnamed_addr constant [6 x i8] c"hello\\00", align 1
@named_obj = external global [40 x i8], align 8
define void @f() {
  ret void
}
"""
    objects = [{
        "name": "named_obj",
        "addr": obj_addr,
        "size": 40,
        "section": ".rodata",
        "bind": "GLOBAL",
    }]
    ctx = make_ctx(gt, level="A", objects=objects,
                   section_data={".rodata": (base, data)})
    res = ctx.resolve_address(obj_addr)
    assert res["name"] == "named_obj", res
    assert res["kind"] == "global" and res["offset"] == 0, res
    ctx.register_for_resolved(res)
    assert ctx.needed_globals["named_obj"] == \
        "@named_obj = external global [40 x i8], align 8"
    out = ctx.generic_line(
        f"  store i64 {obj_addr}, ptr %slot, align 1", set())
    assert "ptrtoint (ptr @named_obj to i64)" in out, out
    assert "@.str" not in out, out

    # A name known only from the lifted module is likewise authoritative.
    ctx_l = make_ctx(
        '@.str = private unnamed_addr constant [6 x i8] c"hello\\00", align 1\n'
        "define void @f() {\n  ret void\n}\n",
        level="A", objects=objects,
        section_data={".rodata": (base, data)})
    ctx_l.cd.lifted_globals["named_obj"] = (
        "@named_obj = external global [40 x i8], align 8")
    res_l = ctx_l.resolve_address(obj_addr)
    assert res_l["name"] == "named_obj", res_l
    ctx_l.register_for_resolved(res_l)
    assert ctx_l.needed_globals["named_obj"] == (
        "@named_obj = external global [40 x i8], align 8")
    out_l = ctx_l.generic_line(
        f"  store i64 {obj_addr}, ptr %slot, align 1", set())
    assert "ptrtoint (ptr @named_obj to i64)" in out_l, out_l
    assert "@.str" not in out_l, out_l


def test_b2_phi_literals_use_shared_integer_filter() -> None:
    line = "  %p = phi i64 [ 67840, %bb1 ]"
    ro_base = 0x10000
    data = bytearray(b"\x01" * 0x1000)
    data[0x900:0x908] = b"\x8c\x91\xff\xff\x8c\x91\xff\xff"
    ctx_syn = make_ctx(
        "define void @f() {\n  ret void\n}\n", level="A",
        section_data={".rodata": (ro_base, bytes(data))})
    assert ctx_syn.resolve_address(67840)["kind"] == "synthetic_rodata"
    # 67840 = 0x10900 lies in non-string .rodata bytes: rejected as a
    # synthetic literal (no address rewrite, no synthetic global).
    assert ctx_syn.generic_line(line, set()) == line
    assert "ptrtoint" not in ctx_syn.generic_line(line, set())
    assert "__rodata_" not in ctx_syn.generic_line(line, set())
    assert ctx_syn.stats["plain_addr_symbolized"] == 0

    # Named-object interior beyond the allowed field offset is rejected.
    ctx_named = make_ctx(
        "define void @f() {\n  ret void\n}\n", level="A",
        objects=[{"name": "big_obj", "addr": 0x10000, "size": 0x1000,
                  "section": ".rodata"}],
        section_data={".rodata": (ro_base, bytes(data))})
    assert ctx_named.resolve_address(67840)["offset"] == 0x900
    assert ctx_named.generic_line(line, set()) == line

    # A function-address coincidence is rejected as well.
    ctx_func = make_ctx("define void @f() {\n  ret void\n}\n", level="A")
    ctx_func.cd.func_name_by_addr[67840 - 208] = "rpl_fopen"
    ctx_func.cd.elf["funcs_by_addr"][67840 - 208] = [{"size": 400}]
    assert ctx_func.resolve_address(67840)["kind"] == "func"
    assert ctx_func.generic_line(line, set()) == line

    # Positive: valid string / named-object addresses are still
    # symbolized in PHIs.
    base = 0x20000
    obj_addr = base + 0x100
    data_pos = (
        b"hello\x00" + b"\x01" * (0x100 - 6)
        + b"hello\x00" + b"\x00" * 58)
    gt = """
@msg = private unnamed_addr constant [6 x i8] c"hello\\00", align 1
@named_obj = external global [40 x i8], align 8
define void @f() {
  ret void
}
"""
    ctx_pos = make_ctx(
        gt, level="A",
        objects=[{"name": "named_obj", "addr": obj_addr, "size": 40,
                  "section": ".rodata"}],
        section_data={".rodata": (base, data_pos)})
    out_str = ctx_pos.generic_line(
        f"  %s = phi i64 [ {base}, %entry ]", set())
    assert "ptrtoint (ptr @msg to i64)" in out_str, out_str
    assert "msg" in ctx_pos.needed_globals
    out_obj = ctx_pos.generic_line(
        f"  %n = phi i64 [ {obj_addr}, %entry ]", set())
    assert "ptrtoint (ptr @named_obj to i64)" in out_obj, out_obj
    assert "ptrtoint (ptr @msg to i64)" not in out_obj, out_obj
    # Small named-object field offsets stay allowed; a plausible
    # synthetic string start is still symbolized.
    out_off = ctx_pos.generic_line(
        f"  %o = phi i64 [ {obj_addr + 8}, %entry ]", set())
    assert ("getelementptr inbounds (i8, ptr @named_obj, i64 8)"
            in out_off), out_off
    ctx_str = make_ctx(
        "define void @f() {\n  ret void\n}\n", level="A",
        section_data={".rodata": (0x30000, b"abc\x00" + b"\x00" * 16)})
    out_syn = ctx_str.generic_line(
        "  %q = phi i64 [ 196608, %entry ]", set())
    assert "ptrtoint (ptr @__rodata_30000 to i64)" in out_syn, out_syn


def test_b3_level_b_and_byval_unaligned_calls_symbolize_literals() -> None:
    base = 0x40000
    fn_addr = base + 0x100
    gt = """
%struct.S = type { i64 }
@.str = private unnamed_addr constant [6 x i8] c"hello\\00", align 1
declare void @callback(ptr)
declare void @take_byval(ptr byval(%struct.S), ptr)
define void @f(ptr %0) {
  call void @take_byval(ptr byval(%struct.S) %0, ptr @callback)
  ret void
}
"""

    # Level B: no GT alignment, lifted i64 parameters keep the
    # historical string / function-pointer immediate symbolization.
    ctx = make_ctx(
        gt, level="B",
        section_data={".rodata": (base, b"hello\x00")})
    ctx.cd.func_name_by_addr[fn_addr] = "callback"
    li_sig = canonicalize.parse_sig_line(
        "declare void @FUN_7000(i64 %RDI.arg, i64 %RSI.arg)")
    ctx.cd.lifted_declares["FUN_7000"] = {
        "line": "declare void @FUN_7000(i64 %RDI.arg, i64 %RSI.arg)",
        "sig": li_sig,
    }
    lifted_sig = canonicalize.parse_sig_line("define void @f()")
    gt_sig = canonicalize.parse_sig_line("define void @f(ptr %0)")
    body = [
        "entry:",
        f"  call void @FUN_7000(i64 {base}, i64 {fn_addr})",
        "  ret void",
    ]
    out_b = ctx.build(lifted_sig, body, gt_sig)
    assert "ptrtoint (ptr @.str to i64)" in out_b, out_b
    assert "ptrtoint (ptr @callback to i64)" in out_b, out_b
    assert "__rodata_" not in out_b, out_b
    assert ctx.stats["plain_addr_symbolized"] >= 2, ctx.stats
    _llvm22_opt_verify(out_b)

    # Level A but byval GT parameter makes sig_is_simple_for_callee
    # reject alignment: the kept lifted i64 signature must keep the
    # same symbolization instead of dropping it via des_type == "i64".
    ctx_a = make_ctx(
        gt, level="A",
        section_data={".rodata": (base, b"hello\x00")})
    ctx_a.cd.func_name_by_addr[fn_addr] = "callback"
    ctx_a.cd.matched_by_lifted["FUN_7000"] = {"gt_name": "take_byval"}
    ctx_a.cd.lifted_declares["FUN_7000"] = {
        "line": "declare void @FUN_7000(i64 %RDI.arg, i64 %RSI.arg)",
        "sig": li_sig,
    }
    out_a = ctx_a.build(lifted_sig, body, gt_sig)
    assert any("take_byval" in x for x in ctx_a.stats["unadapted_callees"]), \
        ctx_a.stats
    assert not any(
        "take_byval" in x for x in ctx_a.stats["aligned_internal_callees"]), \
        ctx_a.stats
    assert "ptrtoint (ptr @.str to i64)" in out_a, out_a
    assert "ptrtoint (ptr @callback to i64)" in out_a, out_a
    assert "__rodata_" not in out_a, out_a
    _llvm22_opt_verify(out_a)

    # Aligned authoritative GT integer params still suppress the
    # rewrite (including unanimous GT vararg tail integer types).
    base_int = 0x44000
    gt_int = """
@.str = private unnamed_addr constant [6 x i8] c"hello\\00", align 1
declare void @take_int(i64)
declare void @vfn(i32, ...)
define void @f() {
  call void @take_int(i64 278528)
  ret void
}
"""
    ctx_i = make_ctx(
        gt_int, level="A",
        section_data={".rodata": (base_int, b"hello\x00")})
    ctx_i.cd.matched_by_lifted["FUN_7000"] = {"gt_name": "take_int"}
    li_int = canonicalize.parse_sig_line(
        "declare void @FUN_7000(i64 %RDI.arg)")
    ctx_i.cd.lifted_declares["FUN_7000"] = {
        "line": "declare void @FUN_7000(i64 %RDI.arg)",
        "sig": li_int,
    }
    ctx_i.cd.lifted_declares["llvm.umin.i64"] = {
        "line": "declare i64 @llvm.umin.i64(i64, i64)",
        "sig": canonicalize.parse_sig_line(
            "declare i64 @llvm.umin.i64(i64, i64)"),
    }
    body_int = [
        "entry:",
        f"  call void @FUN_7000(i64 {base_int})",
        f"  %m = call i64 @llvm.umin.i64(i64 1, i64 {base_int})",
        "  ret void",
    ]
    out_i = ctx_i.build(lifted_sig, body_int,
                        canonicalize.parse_sig_line("define void @f()"))
    assert f"call void @take_int(i64 {base_int})" in out_i, out_i
    assert (f"call i64 @llvm.umin.i64(i64 1, i64 {base_int})"
            in out_i), out_i
    assert "ptrtoint" not in out_i, out_i
    _llvm22_opt_verify(out_i)

    plan_var = {
        "decl_name": "vfn", "decl_line": None, "aligned": True,
        "internal": True, "ret": "void", "param_types": ["i32"],
        "vararg": True, "cc": None, "noreturn": False,
        "gt_sig": canonicalize.parse_sig_line("declare void @vfn(i32, ...)"),
        "lifted_sig": canonicalize.parse_sig_line(
            "define void @FUN_var(i64, i64) {"),
        "gt_tail_types": {0: "i64"},
    }
    ctx_v = make_ctx(
        gt_int, level="A",
        section_data={".rodata": (base_int, b"hello\x00")})
    ctx_v.plans["FUN_var"] = plan_var
    out_v = joined(ctx_v.transform_call_line(
        f"  call void @FUN_var(i64 7, i64 {base_int})", set()))
    assert f"i64 {base_int}" in out_v, out_v
    assert "ptrtoint" not in out_v and "@.str" not in out_v, out_v
    # An undecided vararg tail keeps its pointer symbolization.
    plan_var2 = dict(plan_var)
    plan_var2["gt_tail_types"] = {}
    ctx_v2 = make_ctx(
        gt_int, level="A",
        section_data={".rodata": (base_int, b"hello\x00")})
    ctx_v2.plans["FUN_var"] = plan_var2
    out_v2 = joined(ctx_v2.transform_call_line(
        f"  call void @FUN_var(i64 7, i64 {base_int})", set()))
    assert "ptr @.str" in out_v2, out_v2


def test_b4_one_byte_gt_constants_and_longer_precedence() -> None:
    base = 0x30000
    data = b"\x00x\x00\x00ab\x00" + b"\x01" * 32
    gt = """
@.empty = private unnamed_addr constant [1 x i8] zeroinitializer, align 1
@.x = private unnamed_addr constant [1 x i8] c"x", align 1
define void @f() {
  ret void
}
"""
    ctx = make_ctx(gt, level="A", section_data={".rodata": (base, data)})
    res_empty = ctx.resolve_address(base)
    assert res_empty["name"] == ".empty", res_empty
    assert res_empty["kind"] == "gt_const", res_empty
    out_empty = ctx.generic_line(
        f"  store i64 {base}, ptr %slot, align 1", set())
    assert "ptrtoint (ptr @.empty to i64)" in out_empty, out_empty
    assert "__rodata_" not in out_empty, out_empty
    assert ".empty" in ctx.needed_globals
    res_x = ctx.resolve_address(base + 1)
    assert res_x["name"] == ".x", res_x
    assert res_x["kind"] == "gt_const", res_x
    out_x = ctx.generic_line(
        f"  store i64 {base + 1}, ptr %slot, align 1", set())
    assert "ptrtoint (ptr @.x to i64)" in out_x, out_x
    assert "__rodata_" not in out_x, out_x
    assert ".x" in ctx.needed_globals

    # Longer payloads take precedence over 1-byte constants regardless
    # of GT declaration order.
    gt_long = """
@.empty = private unnamed_addr constant [1 x i8] zeroinitializer, align 1
@.long = private unnamed_addr constant [3 x i8] c"\\00ab", align 1
define void @f() {
  ret void
}
"""
    data_long = b"\x00ab\x00" + b"\x01" * 32
    ctx_long = make_ctx(
        gt_long, level="A",
        section_data={".rodata": (base, data_long)})
    assert ctx_long._gt_const_at(base) == (".long", 0)
    res_long = ctx_long.resolve_address(base)
    assert res_long["name"] == ".long", res_long
    out_long = ctx_long.generic_line(
        f"  store i64 {base}, ptr %slot, align 1", set())
    assert "@.long" in out_long and "__rodata_" not in out_long, out_long


# --- C2: conservative GT internal noreturn body inference -----------------

_C2_NORETURN_POS_MODULE = r"""
declare i32 @fprintf(ptr, ptr, ...)
declare i32 @raise(i32)
declare void @abort() #0
declare void @exit(i32) noreturn
declare void @error(i32, i32, ptr, ...)
attributes #0 = { noreturn }

; Placed first so wrapper_die is only proven after gmp_die in a later
; fixed-point round (the call makes the following loop unreachable).
define internal void @wrapper_die(ptr %msg) {
entry:
  call void @gmp_die(ptr %msg)
  br label %after
after:
  br label %after
}

define internal void @gmp_die(ptr %msg) {
  %r = call i32 (ptr, ptr, ...) @fprintf(ptr null, ptr %msg)
  call void @abort()
  unreachable
}

define internal void @sort_die(ptr %msg, ptr %file) {
  call void (i32, i32, ptr, ...) @error(i32 2, i32 0, ptr %msg, ptr %file)
  unreachable
}

define internal void @write_error() {
  call void @error(i32 1, i32 0, ptr null)
  unreachable
}

define internal void @die_pipe() {
  %r = call i32 @raise(i32 13)
  call void @exit(i32 1)
  unreachable
}
"""

_C2_NORETURN_NEG_MODULE = r"""
declare void @abort() noreturn
declare void @external_die()

define void @has_ret_branch(i1 %c) {
entry:
  br i1 %c, label %die, label %ok
die:
  call void @abort()
  unreachable
ok:
  ret void
}

define void @ret_in_dead_block() {
entry:
  call void @abort()
  br label %dead
dead:
  ret void
}

define void @pure_spin() {
entry:
  br label %loop
loop:
  br label %loop
}

define void @conditional_spin(i1 %c) {
entry:
  br i1 %c, label %die, label %loop
die:
  call void @abort()
  unreachable
loop:
  br label %loop
}

define void @calls_declare_only() {
entry:
  call void @external_die()
  br label %loop
loop:
  br label %loop
}
"""

_C2_ERROR_RETURN_NEG_MODULE = r"""
declare void @error(i32, i32, ptr, ...)
declare void @error_at_line(i32, i32, ptr, i32, ptr, ...)

define i32 @warns_and_returns(i32 %status) {
entry:
  %is_zero = icmp eq i32 %status, 0
  br i1 %is_zero, label %warn, label %die
warn:
  call void (i32, i32, ptr, ...) @error(i32 0, i32 0, ptr null)
  call void (i32, i32, ptr, i32, ptr, ...) @error_at_line(i32 0, i32 0, ptr null, i32 0, ptr null)
  ret i32 0
die:
  call void (i32, i32, ptr, ...) @error(i32 1, i32 0, ptr null)
  unreachable
}

define void @die_line() {
entry:
  call void (i32, i32, ptr, i32, ptr, ...) @error_at_line(i32 1, i32 0, ptr null, i32 0, ptr null)
  unreachable
}
"""

_C2_ERROR_COMMENT_NEG_MODULE = r"""
declare void @error(i32, i32, ptr, ...)

define void @commented_call() {
entry:
  ; call void @error(i32 1, i32 0, ptr null)
  unreachable
}

define void @still_returns() {
entry:
  call void (i32, i32, ptr, ...) @error(i32 0, i32 0, ptr null)
  ret void
}
"""

_C2_HEADER_ATTR_POS_MODULE = r"""
attributes #0 = { noreturn }

define void @literal_header_die() noreturn {
entry:
  br label %spin
spin:
  br label %spin
}

define void @group_header_die() #0 {
entry:
  br label %spin
spin:
  br label %spin
}
"""

_C2_ATTR_SPOOF_NEG_MODULE = r"""
declare void @abort() noreturn
@fake_group = private constant [29 x i8] c"attributes #0 = { noreturn }\00"

; attributes #1 = { noreturn }
attributes #0 = { nounwind }
attributes #1 = { nounwind }

define void @fake_group_loop() #0 {
entry:
  br label %spin
spin:
  br label %spin
}

define void @fake_comment_group_loop() #1 {
entry:
  br label %spin
spin:
  br label %spin
}

define void @helper() { ; noreturn
entry:
  ret void
}

define void @"quoted) noreturn"() {
entry:
  br label %spin
spin:
  br label %spin
}

define void @caller_callsite_noreturn() {
entry:
  call void @helper() noreturn
  br label %spin
spin:
  br label %spin
}

define void @caller_plain_call_then_unreachable() {
entry:
  call void @helper()
  unreachable
}

define void @liar_define_noreturn() noreturn {
entry:
  ret void
}
"""

_C2_B4_GUARD_NEG_MODULE = r"""
declare void @abort() noreturn
declare void @takes(ptr)
attributes #0 = { naked }

define void @asm_ret() {
entry:
  call void asm sideeffect "ret", ""()
  unreachable
}

define void @asm_abort_string_loop() {
entry:
  call void asm sideeffect "call @abort()\0A", ""()
  br label %loop
loop:
  br label %loop
}

define void @asm_abort_string_unreachable() {
entry:
  call void asm sideeffect "call @abort()\0A", ""()
  unreachable
}

define void @arg_ref_only() {
entry:
  call void @takes(ptr @abort)
  br label %loop
loop:
  br label %loop
}

define void @naked_literal_ret() naked {
entry:
  unreachable
}

define void @naked_group_ret() #0 {
entry:
  unreachable
}
"""


def test_gt_noreturn_body_inference_positive_c2() -> None:
    inferred = canonicalize._infer_noreturn_defines(_C2_NORETURN_POS_MODULE)
    expected = {"gmp_die", "sort_die", "write_error", "die_pipe",
                "wrapper_die"}
    assert inferred == expected, inferred
    # The module-level detector used by CanonContext exposes the same set.
    detected = canonicalize.CanonContext._detect_gt_noreturn(
        _C2_NORETURN_POS_MODULE)
    assert detected == expected | {"abort", "exit"}, detected
    assert "error" not in detected, detected
    assert "error_at_line" not in detected, detected
    # Cached detection must return a fresh mutable set each call.
    detected.add("bogus")
    again = canonicalize.CanonContext._detect_gt_noreturn(
        _C2_NORETURN_POS_MODULE)
    assert "bogus" not in again, again


def test_gt_noreturn_body_inference_negative_c2() -> None:
    inferred = canonicalize._infer_noreturn_defines(_C2_NORETURN_NEG_MODULE)
    assert inferred == set(), inferred
    # A declare-only external with no noreturn attribute is never inferred.
    only_decl = "declare void @external_die()\n"
    assert canonicalize._infer_noreturn_defines(only_decl) == set()
    assert canonicalize.CanonContext._detect_gt_noreturn(only_decl) == set()


def test_gt_noreturn_error_conditional_return_negative_c2() -> None:
    inferred = canonicalize._infer_noreturn_defines(
        _C2_ERROR_RETURN_NEG_MODULE)
    assert inferred == {"die_line"}, inferred
    detected = canonicalize.CanonContext._detect_gt_noreturn(
        _C2_ERROR_RETURN_NEG_MODULE)
    assert "error" not in detected, detected
    assert "error_at_line" not in detected, detected
    assert "warns_and_returns" not in detected, detected
    # A commented-out call followed by unreachable must not leak a callee.
    commented = canonicalize.CanonContext._detect_gt_noreturn(
        _C2_ERROR_COMMENT_NEG_MODULE)
    assert "error" not in commented, commented
    assert "still_returns" not in commented, commented
    assert canonicalize._infer_noreturn_defines(
        _C2_ERROR_COMMENT_NEG_MODULE) == {"commented_call"}


def test_gt_noreturn_header_attr_strict_positive_c2() -> None:
    expected = {"literal_header_die", "group_header_die"}
    assert canonicalize._explicit_noreturn_names(
        _C2_HEADER_ATTR_POS_MODULE) == expected
    assert canonicalize._infer_noreturn_defines(
        _C2_HEADER_ATTR_POS_MODULE) == expected
    assert canonicalize.CanonContext._detect_gt_noreturn(
        _C2_HEADER_ATTR_POS_MODULE) == expected


def test_gt_noreturn_attr_spoof_and_callsite_negative_c2() -> None:
    mod = _C2_ATTR_SPOOF_NEG_MODULE
    assert canonicalize._explicit_noreturn_names(mod) == {
        "abort", "liar_define_noreturn"}
    assert canonicalize._explicit_noreturn_names(
        mod, kinds=("define",)) == {"liar_define_noreturn"}
    spoofed = {
        "fake_group_loop",
        "fake_comment_group_loop",
        "helper",
        "quoted) noreturn",
        "caller_callsite_noreturn",
        "liar_define_noreturn",
    }
    inferred = canonicalize._infer_noreturn_defines(mod)
    assert inferred == {"caller_plain_call_then_unreachable"}, inferred
    assert not (inferred & spoofed), inferred
    detected = canonicalize.CanonContext._detect_gt_noreturn(mod)
    assert not (detected & spoofed), detected
    assert "abort" in detected, detected


def test_noreturn_inline_asm_naked_guards_c2() -> None:
    mod = _C2_B4_GUARD_NEG_MODULE
    inferred = canonicalize._infer_noreturn_defines(mod)
    assert inferred == set(), inferred
    detected = canonicalize.CanonContext._detect_gt_noreturn(mod)
    assert detected == {"abort"}, detected
    assert canonicalize._call_callee_name(
        'call void asm sideeffect "call @abort()\\0A", ""()') is None
    assert canonicalize._call_callee_name(
        "call void %fp(ptr @abort)") is None
    assert canonicalize._call_callee_name(
        "  %r = call i32 (ptr, ...) @printf(ptr null)") == "printf"


def test_gt_noreturn_worklist_chain_c2() -> None:
    n = 300
    parts = ["declare void @abort() noreturn\n"]
    for i in range(n):
        if i == n - 1:
            body = "  call void @abort()\n  unreachable\n"
        else:
            body = (
                f"  call void @f{i + 1}()\n"
                "  br label %after\n"
                "after:\n"
                "  br label %after\n"
            )
        parts.append(f"define void @f{i}() {{\nentry:\n{body}}}\n")
    inferred = canonicalize._infer_noreturn_defines("".join(parts))
    assert inferred == {f"f{i}" for i in range(n)}, len(inferred)


def test_gt_noreturn_inference_from_bc_c2() -> None:
    llvm_as = os.path.join(canonicalize.LLVM_BIN_DIR, "llvm-as")
    if not os.path.exists(llvm_as):
        return
    with tempfile.TemporaryDirectory() as td:
        paths = {}
        for name, text in (
                ("pos", _C2_NORETURN_POS_MODULE),
                ("neg", _C2_NORETURN_NEG_MODULE),
                ("spoof", _C2_ATTR_SPOOF_NEG_MODULE),
                ("b4", _C2_B4_GUARD_NEG_MODULE),
                ("header", _C2_HEADER_ATTR_POS_MODULE)):
            ll = os.path.join(td, name + ".ll")
            bc = os.path.join(td, name + ".bc")
            with open(ll, "w") as fh:
                fh.write(text)
            r = subprocess.run([llvm_as, ll, "-o", bc],
                               capture_output=True, text=True)
            assert r.returncode == 0, r.stderr
            paths[name] = bc
        assert canonicalize._bc_noreturn_defines(paths["pos"]) == {
            "gmp_die", "sort_die", "write_error", "die_pipe",
            "wrapper_die"}
        assert canonicalize._bc_noreturn_defines(paths["neg"]) == set()
        assert canonicalize._bc_noreturn_defines(paths["spoof"]) == {
            "caller_plain_call_then_unreachable"}
        assert canonicalize._bc_noreturn_defines(paths["b4"]) == set()
        assert canonicalize._bc_noreturn_defines(paths["header"]) == {
            "literal_header_die", "group_header_die"}


def test_sync_noreturn_declares_bilateral_c2() -> None:
    gt = """
declare void @sort_die(ptr, ptr)
declare void @other()
define void @f() {
  call void @sort_die(ptr null, ptr null)
  call void @other()
  ret void
}
"""
    li = """
declare void @sort_die(ptr, ptr)
declare void @other()
define void @f() {
  call void @sort_die(ptr null, ptr null)
  call void @other()
  ret void
}
"""
    gt2, li2, stats = canonicalize.sync_noreturn_declares(
        gt, li, ["sort_die", "other", "f"], "f")
    assert stats.get("noreturn_synced") == 2, stats
    assert stats.get("names") == ["other", "sort_die"], stats
    for out in (gt2, li2):
        assert "declare void @sort_die(ptr, ptr) noreturn" in out
        assert "declare void @other() noreturn" in out
        assert "define void @f()" in out
    # Names declared on only one side are left untouched on both sides.
    gt_one = "declare void @only_gt()\ndefine void @f() {\n  ret void\n}\n"
    li_one = "declare void @only_li()\ndefine void @f() {\n  ret void\n}\n"
    g3, l3, st3 = canonicalize.sync_noreturn_declares(
        gt_one, li_one, ["only_gt", "only_li"], "f")
    assert st3.get("noreturn_synced") == 0, st3
    assert g3 == gt_one and l3 == li_one


def test_sync_noreturn_declares_mixed_single_side_c2() -> None:
    gt = """declare void @A(ptr)
declare void @B(ptr)
define void @f() {
  call void @A(ptr null)
  call void @B(ptr null)
  ret void
}
"""
    li = """declare void @A(ptr)
declare void @C(ptr)
define void @f() {
  call void @A(ptr null)
  call void @C(ptr null)
  ret void
}
"""
    g2, l2, stats = canonicalize.sync_noreturn_declares(
        gt, li, ["A", "B", "C"], "f")
    assert stats == {"noreturn_synced": 1, "names": ["A"]}, stats
    assert "declare void @A(ptr) noreturn" in g2.splitlines()
    assert "declare void @A(ptr) noreturn" in l2.splitlines()
    assert "declare void @B(ptr)" in g2.splitlines()
    assert "declare void @B(ptr) noreturn" not in g2
    assert "declare void @B" not in l2
    assert "declare void @C(ptr)" in l2.splitlines()
    assert "declare void @C(ptr) noreturn" not in l2
    assert "declare void @C" not in g2


def test_sync_noreturn_declares_one_side_existing_c2() -> None:
    gt = ("declare void @sort_die(ptr, ptr) noreturn\n"
          "define void @f() {\n"
          "  ret void\n"
          "}\n")
    li = ("declare void @sort_die(ptr, ptr)\n"
          "define void @f() {\n"
          "  ret void\n"
          "}\n")
    g2, l2, stats = canonicalize.sync_noreturn_declares(
        gt, li, ["sort_die"], "f")
    assert stats == {"noreturn_synced": 1, "names": ["sort_die"]}, stats
    assert g2 == gt
    assert "declare void @sort_die(ptr, ptr) noreturn" in l2.splitlines()
    # Symmetric direction: missing on GT, already present on LI.
    g3, l3, stats3 = canonicalize.sync_noreturn_declares(
        li, gt, ["sort_die"], "f")
    assert stats3 == {"noreturn_synced": 1, "names": ["sort_die"]}, stats3
    assert "declare void @sort_die(ptr, ptr) noreturn" in g3.splitlines()
    assert l3 == gt
    # Already present on both sides: no change and no sync count.
    g4, l4, stats4 = canonicalize.sync_noreturn_declares(
        gt, gt, ["sort_die"], "f")
    assert stats4 == {"noreturn_synced": 0, "names": []}, stats4
    assert g4 == gt and l4 == gt


def test_sync_noreturn_declares_comment_and_token_accuracy_c2() -> None:
    gt = ("declare void @has_noreturn_in_name(ptr) ; noreturn in comment\n"
          "define void @f() {\n"
          "  ret void\n"
          "}\n")
    li = ("declare void @has_noreturn_in_name(ptr)\n"
          "define void @f() {\n"
          "  ret void\n"
          "}\n")
    g2, l2, stats = canonicalize.sync_noreturn_declares(
        gt, li, ["has_noreturn_in_name"], "f")
    assert stats == {"noreturn_synced": 1,
                     "names": ["has_noreturn_in_name"]}, stats
    assert ("declare void @has_noreturn_in_name(ptr) noreturn "
            "; noreturn in comment") in g2.splitlines()
    assert ("declare void @has_noreturn_in_name(ptr) noreturn"
            in l2.splitlines())
    # Attribute-group noreturn already present on one side counts.
    gt_group = ("attributes #0 = { noreturn }\n"
                "declare void @A(ptr) #0\n"
                "define void @f() {\n"
                "  ret void\n"
                "}\n")
    li_group = ("declare void @A(ptr)\n"
                "define void @f() {\n"
                "  ret void\n"
                "}\n")
    g3, l3, stats3 = canonicalize.sync_noreturn_declares(
        gt_group, li_group, ["A"], "f")
    assert stats3 == {"noreturn_synced": 1, "names": ["A"]}, stats3
    assert g3 == gt_group
    assert "declare void @A(ptr) noreturn" in l3.splitlines()

_METADATA_NAME_CHARSET_MODULE = """
!0 = !{i32 1}
!1 = !{i32 2}
!2 = !{i32 3}
!3 = !{i32 4}
!4 = !{i32 5}
!foo-bar = !{!0}
!a$b.c-d = !{!1}
!.foo = !{!2}
!-foo = !{!3}
!$foo = !{!4}
define i32 @f(i32 %x) {
entry:
  %a = add i32 %x, 1, !foo-bar !0
  %b = add i32 %a, 2, !a$b.c-d !1
  %c = add i32 %b, 3, !.foo !2
  %d = add i32 %c, 4, !-foo !3
  %e = add i32 %d, 5, !$foo !4
  ret i32 %e
}
""".lstrip()


def test_metadata_name_charset_strip_text_and_generic_line() -> None:
    module = _METADATA_NAME_CHARSET_MODULE
    _llvm22_opt_verify(module)

    stripped, stats = canonicalize.strip_text(module)
    assert not re.search(r"![-A-Za-z$_.]", stripped), stripped
    assert stats["metadata_attachments_stripped"] == 5, stats
    _llvm22_opt_verify(stripped)

    ctx = make_ctx("define void @f() {\n  ret void\n}\n")
    cases = [
        ("  %a = add i32 %x, 1, !foo-bar !0", "  %a = add i32 %x, 1"),
        ("  %a = add i32 %x, 1, !a$b.c-d !1", "  %a = add i32 %x, 1"),
        ("  %a = add i32 %x, 1, !.foo !2", "  %a = add i32 %x, 1"),
        ("  %a = add i32 %x, 1, !-foo !3", "  %a = add i32 %x, 1"),
        ("  %a = add i32 %x, 1, !$foo !4", "  %a = add i32 %x, 1"),
    ]
    for line, expected in cases:
        assert ctx.generic_line(line, set()) == expected, line
    assert ctx.stats["metadata_stripped"] == len(cases), ctx.stats


_CACHE_A1_MODULE = """
declare void @abort() noreturn

define i32 @helper(i32 %a, i32 %dead) {
entry:
  ret i32 %a
}

define i32 @caller(i32 %x) {
entry:
  %r = call i32 @helper(i32 %x, i32 7)
  ret i32 %r
}

define void @die() {
entry:
  call void @abort()
  unreachable
}
"""


def test_cache_a1_shared_bitcode_disassembly_and_bundle() -> None:
    llvm_as = os.path.join(canonicalize.LLVM_BIN_DIR, "llvm-as")
    if not os.path.exists(llvm_as):
        return
    align_mod = canonicalize.align_mod
    with tempfile.TemporaryDirectory() as td:
        ll = os.path.join(td, "a1.bc.ll")
        bc = os.path.join(td, "a1.bc")
        with open(ll, "w") as fh:
            fh.write(_CACHE_A1_MODULE)
        r = subprocess.run([llvm_as, ll, "-o", bc],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr

        orig_run = canonicalize.subprocess.run

        def run_flow():
            calls = []
            canonicalize.clear_caches()

            def counting_run(cmd, *a, **kw):
                calls.append([str(x) for x in cmd])
                return orig_run(cmd, *a, **kw)

            with mock.patch.object(
                    canonicalize.subprocess, "run",
                    side_effect=counting_run):
                d1 = align_mod.bc_defines(bc)
                raw1 = canonicalize.llvm_dis(bc)
                raw2 = canonicalize.llvm_dis(bc)
                d2 = align_mod.bc_defines(bc)
                dead = canonicalize.build_dead_map([bc], workers=1)
                widths = canonicalize.build_demanded_param_widths(
                    [bc], workers=1)
                widths2 = canonicalize.build_demanded_param_widths(
                    [bc], workers=1)
                idx = canonicalize.build_gt_definition_index(
                    [bc], workers=1)
                nr = canonicalize._bc_noreturn_defines(bc)
                nr2 = canonicalize._bc_noreturn_defines(bc)
            result = {
                "defines": d1, "raw1": raw1, "raw2": raw2, "d2": d2,
                "dead": dead, "widths": widths, "widths2": widths2,
                "idx": idx, "nr": nr, "nr2": nr2,
            }
            return result, calls

        try:
            res1, calls1 = run_flow()
            res2, calls2 = run_flow()
            assert res1 == res2
            assert res1["raw1"] == res1["raw2"]
            assert "define i32 @helper" in res1["raw1"]
            assert res1["defines"] == res1["d2"]
            assert "helper" in res1["defines"]
            assert res1["dead"]["helper"] == [1], res1["dead"]
            assert res1["widths"] == res1["widths2"]
            assert res1["widths"]["helper"][1] == 0, res1["widths"]
            assert res1["idx"].get("helper") == [bc], res1["idx"]
            assert res1["nr"] == res1["nr2"] == {"die"}, res1["nr"]
            for calls in (calls1, calls2):
                dis = [c for c in calls
                       if os.path.basename(c[0]) == "llvm-dis"]
                opt = [c for c in calls
                       if os.path.basename(c[0]) == "opt"
                       and "-passes=mem2reg,dce" in c]
                assert len(dis) == 1, calls
                assert len(opt) == 1, calls
            # Returned mutable containers must not alias cached entries.
            res1["defines"]["bogus"] = "x"
            assert "bogus" not in align_mod.bc_defines(bc)
            res1["nr"].add("bogus")
            assert "bogus" not in canonicalize._bc_noreturn_defines(bc)

            # Concurrent requests for the same bitcode use one llvm-dis.
            import concurrent.futures
            canonicalize.clear_caches()
            calls = []

            def counting_run2(cmd, *a, **kw):
                calls.append([str(x) for x in cmd])
                return orig_run(cmd, *a, **kw)

            with mock.patch.object(
                    canonicalize.subprocess, "run",
                    side_effect=counting_run2):
                with concurrent.futures.ThreadPoolExecutor(
                        max_workers=8) as ex:
                    raws = list(ex.map(
                        lambda _i: canonicalize.llvm_dis(bc), range(4)))
                    defs = list(ex.map(
                        lambda _i: align_mod.bc_defines(bc), range(4)))
            assert len(set(raws)) == 1 and "define i32 @helper" in raws[0]
            assert all(d == res1["defines"] or "bogus" not in d
                       for d in defs)
            dis = [c for c in calls if os.path.basename(c[0]) == "llvm-dis"]
            assert len(dis) == 1, calls

            # Bounded LRU eviction sanity.
            small = align_mod.BoundedCache(maxsize=2)
            small.put("a", 1)
            small.put("b", 2)
            assert small.get("a") == 1
            small.put("c", 3)
            assert len(small) == 2
            assert small.get("b") is None
            assert small.get("a") == 1 and small.get("c") == 3
        finally:
            canonicalize.clear_caches()


def test_cache_a2_verify_shared_format_flags_and_timeout() -> None:
    canonicalize.clear_caches()
    orig_run = canonicalize.subprocess.run
    try:
        good = "define void @a2_cache_good() {\n  ret void\n}\n"
        bad = "define void @a2_cache_bad() {\n  ret i32 1\n}\n"
        calls = []

        def counting_run(cmd, *a, **kw):
            calls.append([str(x) for x in cmd])
            return orig_run(cmd, *a, **kw)

        with mock.patch.object(
                canonicalize.subprocess, "run",
                side_effect=counting_run):
            assert canonicalize.verify_text(good) == (True, "")
            assert canonicalize.verify_ir_text(good, "t") == (True, "", 0)
            assert len(calls) == 1, calls
            assert canonicalize.verify_text(good) == (True, "")
            assert len(calls) == 1, calls
            ok_b, msg_b = canonicalize.verify_text(bad)
            assert not ok_b and "error:" in msg_b, msg_b
            assert len(calls) == 2, calls
            assert canonicalize.verify_text(bad) == (ok_b, msg_b)
            ok_ib, msg_ib, rc_ib = canonicalize.verify_ir_text(bad, "t")
            assert not ok_ib and rc_ib == 1, msg_ib
            assert len(calls) == 2, calls

        # Format differences are preserved from the shared raw outcome.
        canonicalize.clear_caches()
        fake_text = "define void @a2_cache_fake() {\n  ret void\n}\n"
        fake_calls = []

        def fake_run(cmd, *a, **kw):
            fake_calls.append([str(x) for x in cmd])
            return types.SimpleNamespace(
                returncode=1, stderr="e1\ne2\ne3\ne4\n", stdout="out")

        with mock.patch.object(
                canonicalize.subprocess, "run", side_effect=fake_run):
            assert canonicalize.verify_text(fake_text) == (
                False, "e1\ne2\ne3\ne4\nout")
            assert canonicalize.verify_ir_text(fake_text, "t") == (
                False, "e1 | e2 | e3", 1)
            assert len(fake_calls) == 1, fake_calls
            same = canonicalize._verify_subprocess_cached(fake_text)
            assert same == (1, "e1\ne2\ne3\ne4\n", "out")
            assert len(fake_calls) == 1, fake_calls
            other_flags = ("-passes=verify", "-disable-output",
                           "-opaque-pointers")
            other = canonicalize._verify_subprocess_cached(
                fake_text, flags=other_flags)
            assert other == (1, "e1\ne2\ne3\ne4\n", "out")
            assert len(fake_calls) == 2, fake_calls
            assert "-opaque-pointers" in fake_calls[1], fake_calls[1]
            # Different text is an independent cache key.
            other_text = fake_text + "; distinct\n"
            assert canonicalize.verify_text(other_text) == (
                False, "e1\ne2\ne3\ne4\nout")
            assert len(fake_calls) == 3, fake_calls

        # Timeout/exception results must never be cached.
        canonicalize.clear_caches()
        timeout_text = "define void @a2_timeout_probe() {\n  ret void\n}\n"
        timeout_calls = []

        def timeout_run(cmd, *a, **kw):
            timeout_calls.append([str(x) for x in cmd])
            raise subprocess.TimeoutExpired(cmd, 120)

        with mock.patch.object(
                canonicalize.subprocess, "run", side_effect=timeout_run):
            ok1, msg1 = canonicalize.verify_text(timeout_text)
            assert not ok1 and "TimeoutExpired" in msg1, msg1
            assert len(timeout_calls) == 1, timeout_calls
            ok2, msg2 = canonicalize.verify_text(timeout_text)
            assert not ok2 and "TimeoutExpired" in msg2, msg2
            assert len(timeout_calls) == 2, timeout_calls
            ok3, msg3, rc3 = canonicalize.verify_ir_text(timeout_text, "t")
            assert not ok3 and rc3 == -1 and "timed out" in msg3, msg3
            assert len(timeout_calls) == 3, timeout_calls
    finally:
        canonicalize.clear_caches()


def test_cache_a3_text_memoization_isolation_and_mutability() -> None:
    canonicalize.clear_caches()
    text = (
        "@.s = private constant [2 x i8] c\"hi\"\n"
        "attributes #1 = { noreturn }\n"
        "attributes #2 = { naked }\n"
        "declare void @die() #1\n"
        "declare void @\"q id\"()\n"
        "define void @f(i32 %x) {\n"
        "  call void @die()\n"
        "  unreachable\n"
        "}\n"
    )
    try:
        # _mask_ll_text memoizes full-text results per mask_identifiers.
        orig_mask_line = canonicalize._mask_ll_line
        mask_cnt = [0]

        def counting_mask_line(line, mask_identifiers=True):
            mask_cnt[0] += 1
            return orig_mask_line(
                line, mask_identifiers=mask_identifiers)

        with mock.patch.object(
                canonicalize, "_mask_ll_line",
                side_effect=counting_mask_line):
            m1 = canonicalize._mask_ll_text(text)
            c1 = mask_cnt[0]
            assert c1 == len(text.splitlines()), (c1, text.splitlines())
            m2 = canonicalize._mask_ll_text(text)
            assert m2 == m1 and mask_cnt[0] == c1
            m3 = canonicalize._mask_ll_text(
                text, mask_identifiers=False)
            assert m3 != m1 and mask_cnt[0] == 2 * c1
            m4 = canonicalize._mask_ll_text(
                text, mask_identifiers=False)
            assert m4 == m3 and mask_cnt[0] == 2 * c1

        # _attr_groups_with hits only once and returns fresh sets.
        canonicalize.clear_caches()
        orig_mask_text = canonicalize._mask_ll_text
        with mock.patch.object(
                canonicalize, "_mask_ll_text",
                wraps=orig_mask_text) as mm:
            g1 = canonicalize._attr_groups_with(text, "noreturn")
            assert g1 == {"1"} and mm.call_count == 1, (g1, mm.call_count)
            g2 = canonicalize._attr_groups_with(text, "noreturn")
            assert g2 == {"1"} and mm.call_count == 1
            g1.add("999")
            g3 = canonicalize._attr_groups_with(text, "noreturn")
            assert g3 == {"1"} and "999" not in g3
            g4 = canonicalize._attr_groups_with(text, "naked")
            assert g4 == {"2"} and mm.call_count == 2

        # _explicit_noreturn_names hits only once per (text, kinds).
        canonicalize.clear_caches()
        orig_header_parts = canonicalize._header_parts
        with mock.patch.object(
                canonicalize, "_header_parts",
                side_effect=orig_header_parts) as hp:
            e1 = canonicalize._explicit_noreturn_names(text)
            c1 = hp.call_count
            assert e1 == {"die"} and c1 > 0, (e1, c1)
            e2 = canonicalize._explicit_noreturn_names(text)
            assert e2 == {"die"} and hp.call_count == c1
            e1.add("polluted")
            e3 = canonicalize._explicit_noreturn_names(text)
            assert e3 == {"die"} and "polluted" not in e3
            e4 = canonicalize._explicit_noreturn_names(
                text, kinds=("define",))
            assert e4 == set() and hp.call_count > c1
            assert canonicalize._explicit_noreturn_names(
                text + "; other\n") == {"die"}

        # _infer_noreturn_defines hits only once per full text content.
        canonicalize.clear_caches()
        orig_define_bodies = canonicalize._llvm_define_bodies
        with mock.patch.object(
                canonicalize, "_llvm_define_bodies",
                side_effect=orig_define_bodies) as ldb:
            i1 = canonicalize._infer_noreturn_defines(text)
            c1 = ldb.call_count
            assert i1 == {"f"} and c1 > 0, (i1, c1)
            i2 = canonicalize._infer_noreturn_defines(text)
            assert i2 == {"f"} and ldb.call_count == c1
            i1.add("polluted")
            i3 = canonicalize._infer_noreturn_defines(text)
            assert i3 == {"f"} and "polluted" not in i3
            i4 = canonicalize._infer_noreturn_defines(text + "; other\n")
            assert i4 == {"f"} and ldb.call_count > c1
    finally:
        canonicalize.clear_caches()


def test_cache_a4_bc_noreturn_failure_not_cached() -> None:
    canonicalize.clear_caches()
    align_mod = canonicalize.align_mod
    try:
        with tempfile.TemporaryDirectory() as td:
            bc = os.path.join(td, "nr.bc")
            with open(bc, "w") as fh:
                fh.write("dummy")
            key = align_mod._bc_raw_cache_key(
                bc, canonicalize.LLVM_DIS)
            assert key is not None
            good = (
                "define void @die() {\n"
                "entry:\n"
                "  call void @abort()\n"
                "  unreachable\n"
                "}\n"
            )
            dis_calls = []

            def fake_dis(path, llvm_dis=None, timeout=None):
                dis_calls.append(path)
                if len(dis_calls) == 1:
                    return None
                return good

            with mock.patch.object(
                    align_mod, "bc_disassembly", side_effect=fake_dis):
                assert canonicalize._bc_noreturn_defines(bc) == set()
                assert len(dis_calls) == 1
                assert key not in canonicalize._BC_NORETURN_CACHE
                # Recovery retries instead of reusing the failed result.
                assert canonicalize._bc_noreturn_defines(bc) == {"die"}
                assert len(dis_calls) == 2
                assert key in canonicalize._BC_NORETURN_CACHE
                assert canonicalize._bc_noreturn_defines(bc) == {"die"}
                assert len(dis_calls) == 2

            # A genuinely empty successful parse is still cached.
            empty_bc = os.path.join(td, "empty.bc")
            with open(empty_bc, "w") as fh:
                fh.write("dummy2")
            empty_key = align_mod._bc_raw_cache_key(
                empty_bc, canonicalize.LLVM_DIS)
            empty_calls = []

            def fake_empty_dis(path, llvm_dis=None, timeout=None):
                empty_calls.append(path)
                return ""

            with mock.patch.object(
                    align_mod, "bc_disassembly",
                    side_effect=fake_empty_dis):
                assert canonicalize._bc_noreturn_defines(empty_bc) == set()
                assert canonicalize._bc_noreturn_defines(empty_bc) == set()
                assert len(empty_calls) == 1
                assert empty_key in canonicalize._BC_NORETURN_CACHE
    finally:
        canonicalize.clear_caches()


def test_cache_a5_bc_analysis_opt_failure_not_cached() -> None:
    canonicalize.clear_caches()
    align_mod = canonicalize.align_mod
    try:
        with tempfile.TemporaryDirectory() as td:
            bc = os.path.join(td, "opt.bc")
            with open(bc, "w") as fh:
                fh.write("dummy")
            raw = (
                "define i32 @helper(i32 %a, i32 %dead) {\n"
                "entry:\n"
                "  ret i32 %a\n"
                "}\n"
            )
            key = canonicalize._bc_norm_cache_key(bc)
            assert key is not None
            opt_calls = []

            def fake_opt(text, passes, suffix="in"):
                opt_calls.append(passes)
                if len(opt_calls) == 1:
                    return False, "", "TimeoutExpired"
                return True, text, ""

            with mock.patch.object(
                    align_mod, "bc_disassembly", return_value=raw), \
                 mock.patch.object(
                    canonicalize.cv2, "opt_pass", side_effect=fake_opt):
                b1 = canonicalize._get_bc_analysis(bc)
                assert b1 is not None and b1.opt_ok is False
                assert len(opt_calls) == 1
                assert key not in canonicalize._BC_NORM_CACHE
                # After opt recovers, the bundle is recomputed and cached.
                b2 = canonicalize._get_bc_analysis(bc)
                assert b2 is not None and b2.opt_ok is True
                assert len(opt_calls) == 2
                assert key in canonicalize._BC_NORM_CACHE
                b3 = canonicalize._get_bc_analysis(bc)
                assert b3 is b2
                assert len(opt_calls) == 2
    finally:
        canonicalize.clear_caches()


def test_cache_a6_bc_file_and_tool_invalidation() -> None:
    canonicalize.clear_caches()
    align_mod = canonicalize.align_mod
    try:
        with tempfile.TemporaryDirectory() as td:
            bc = os.path.join(td, "x.bc")
            with open(bc, "w") as fh:
                fh.write("v1")
            calls = []
            outputs = iter((
                "define i32 @one() {\n  ret i32 1\n}\n",
                "define i32 @two() {\n  ret i32 2\n}\n",
                "define i32 @three() {\n  ret i32 3\n}\n",
                "define i32 @four() {\n  ret i32 4\n}\n",
            ))

            def fake_run(cmd, *a, **kw):
                calls.append([str(x) for x in cmd])
                return types.SimpleNamespace(
                    returncode=0, stdout=next(outputs), stderr="")

            tool1 = "/fake/llvm-dis-1"
            tool2 = "/fake/llvm-dis-2"
            with mock.patch.object(
                    align_mod.subprocess, "run", side_effect=fake_run):
                out1 = align_mod.bc_disassembly(bc, llvm_dis=tool1)
                assert "define i32 @one" in out1 and len(calls) == 1
                assert align_mod.bc_disassembly(
                    bc, llvm_dis=tool1) == out1
                assert len(calls) == 1
                d1 = align_mod.bc_defines(bc, llvm_dis=tool1)
                assert set(d1) == {"one"} and len(calls) == 1

                # mtime change invalidates both disassembly and defines.
                st = os.stat(bc)
                os.utime(bc, ns=(st.st_atime_ns,
                                 st.st_mtime_ns + 1_000_000_000))
                out2 = align_mod.bc_disassembly(bc, llvm_dis=tool1)
                assert "define i32 @two" in out2 and len(calls) == 2
                d2 = align_mod.bc_defines(bc, llvm_dis=tool1)
                assert set(d2) == {"two"} and len(calls) == 2

                # size change with unchanged mtime also invalidates.
                st2 = os.stat(bc)
                with open(bc, "a") as fh:
                    fh.write("more")
                os.utime(bc, ns=(st2.st_atime_ns, st2.st_mtime_ns))
                out3 = align_mod.bc_disassembly(bc, llvm_dis=tool1)
                assert "define i32 @three" in out3 and len(calls) == 3
                d3 = align_mod.bc_defines(bc, llvm_dis=tool1)
                assert set(d3) == {"three"} and len(calls) == 3

                # tool change invalidates even for the same file stat.
                out4 = align_mod.bc_disassembly(bc, llvm_dis=tool2)
                assert "define i32 @four" in out4 and len(calls) == 4
                assert calls[-1][0] == tool2
                d4 = align_mod.bc_defines(bc, llvm_dis=tool2)
                assert set(d4) == {"four"} and len(calls) == 4
    finally:
        canonicalize.clear_caches()


def test_cache_a7_verify_cached_message_stable_path() -> None:
    canonicalize.clear_caches()
    bad = "define void @a7_cache_bad() {\n  ret i32 1\n}\n"
    seen = []

    def fake_run(cmd, *a, **kw):
        path = str(cmd[-1])
        seen.append(path)
        return types.SimpleNamespace(
            returncode=1,
            stderr=f"{path}: error: expected type\n",
            stdout="")

    try:
        with mock.patch.object(
                canonicalize.subprocess, "run", side_effect=fake_run):
            ok1, msg1 = canonicalize.verify_text(bad)
            assert not ok1
            assert "<verify.ll>" in msg1, msg1
            assert seen[0] not in msg1, msg1
            assert not os.path.exists(seen[0])
            ok2, msg2 = canonicalize.verify_text(bad)
            assert (ok2, msg2) == (False, msg1)
            assert len(seen) == 1
            assert seen[0] not in msg2, msg2
            ok3, msg3, rc3 = canonicalize.verify_ir_text(bad, "t")
            assert not ok3 and rc3 == 1
            assert "<verify.ll>" in msg3, msg3
            assert seen[0] not in msg3, msg3
            assert len(seen) == 1
    finally:
        canonicalize.clear_caches()


if __name__ == "__main__":
    test_indirect_i64_args_to_ptr_return_unchanged()
    test_indirect_i64_to_i32_arg_and_i32_return_to_i64()
    test_indirect_tail_void_ptr_i64()
    test_indirect_return_ptr_to_i64()
    test_indirect_ambiguous_signatures_left_untouched()
    test_indirect_arity_mismatch_left_untouched()
    test_indirect_tail_extra_args_dropped_positive_c5()
    test_indirect_tail_ambiguous_signatures_left_untouched()
    test_indirect_tail_prefix_type_mismatch_left_untouched()
    test_indirect_tail_vararg_not_dropped_negative()
    test_indirect_tail_b2_longer_signature_veto_negative()
    test_indirect_tail_b3_exact_arity_incompatible_no_downgrade()
    test_indirect_exact_arity_priority_positive()
    test_indirect_tail_mixed_float_int_drop_positive()
    test_indirect_musttail_signature_change_left_untouched()
    test_indirect_float_mismatch_left_untouched()
    test_indirect_void_drop_guard()
    test_indirect_alignment_only_at_level_a()
    test_indirect_build_routing()
    test_ptr_lift_store_provenance()
    test_ptr_lift_load_add_reverse_reach_and_failsafe_c2()
    test_ptr_lift_slot_qualification_and_reaches_precision_c2()
    test_ptr_lift_trusted_struct_heap_slot_positive()
    print("  PASS test_ptr_lift_trusted_struct_heap_slot_positive", flush=True)
    test_ptr_lift_trusted_slot_negative_guards()
    print("  PASS test_ptr_lift_trusted_slot_negative_guards", flush=True)
    test_ptr_lift_cfg_reachability_guards_b1()
    print("  PASS test_ptr_lift_cfg_reachability_guards_b1", flush=True)
    test_ptr_lift_alias_closure_guards_b2()
    print("  PASS test_ptr_lift_alias_closure_guards_b2", flush=True)
    test_ptr_lift_cfg_same_line_label_and_catchret_b1()
    print("  PASS test_ptr_lift_cfg_same_line_label_and_catchret_b1", flush=True)
    test_ptr_lift_cfg_multiline_invoke_catchswitch_b1()
    print("  PASS test_ptr_lift_cfg_multiline_invoke_catchswitch_b1", flush=True)
    test_ptr_lift_cfg_callbr_result_b1()
    print("  PASS test_ptr_lift_cfg_callbr_result_b1", flush=True)
    test_ptr_lift_cfg_comment_and_asm_string_ignored_b1()
    print("  PASS test_ptr_lift_cfg_comment_and_asm_string_ignored_b1", flush=True)
    test_ptr_lift_reverse_root_and_sibling_alias_b2()
    print("  PASS test_ptr_lift_reverse_root_and_sibling_alias_b2", flush=True)
    test_ptr_lift_ptrtoint_arith_alias_b2()
    print("  PASS test_ptr_lift_ptrtoint_arith_alias_b2", flush=True)
    test_ptr_lift_freeze_and_general_select_alias_b2()
    print("  PASS test_ptr_lift_freeze_and_general_select_alias_b2", flush=True)
    test_ptr_lift_select_slot_bidirectional_alias_b2()
    print("  PASS test_ptr_lift_select_slot_bidirectional_alias_b2", flush=True)
    test_ptr_lift_phi_ptr_slot_bidirectional_alias_b2()
    print("  PASS test_ptr_lift_phi_ptr_slot_bidirectional_alias_b2", flush=True)
    test_ptr_lift_inttoptr_arith_slot_bidirectional_alias_b2()
    print("  PASS test_ptr_lift_inttoptr_arith_slot_bidirectional_alias_b2", flush=True)
    test_global_declared_ptr_anchor_b4()
    print("  PASS test_global_declared_ptr_anchor_b4", flush=True)
    test_ptr_lift_quoted_and_multiline_label_refs_b1()
    print("  PASS test_ptr_lift_quoted_and_multiline_label_refs_b1",
          flush=True)
    test_ptr_lift_phi_const_expr_incoming_b2()
    print("  PASS test_ptr_lift_phi_const_expr_incoming_b2", flush=True)
    test_ptr_lift_select_phi_freeze_constexpr_ptr_roots_b2()
    print("  PASS test_ptr_lift_select_phi_freeze_constexpr_ptr_roots_b2",
          flush=True)
    test_ptr_lift_non_alias_unknown_call_guard_b1()
    print("  PASS test_ptr_lift_non_alias_unknown_call_guard_b1",
          flush=True)
    test_ptr_lift_scc_loop_phi_add()
    test_ptr_lift_scc_loop_phi_sub()
    test_ptr_lift_scc_fwrite_wait_external_int_phi_offset()
    test_ptr_lift_scc_external_integer_candidate_offset()
    test_ptr_lift_scc_negative_cases()
    test_ptr_lift_ptr_taint_negative_cases()
    test_ptr_lift_scc_select_recurrence()
    test_ptr_lift_non_cyclic_phi_not_counted_as_scc()
    test_ptr_lift_scc_dependent_topological()
    test_ptr_lift_scc_phi_insert_between_phis_contiguous()
    test_llvm22_opt_verify_missing_opt_fails_explicitly()
    test_rodata_jump_table_indexed_sizing()
    test_rodata_string_stays_short_but_indexed_spans()
    test_symbolize_rodata_folds_indexed_jump_table_load()
    test_symbolize_rodata_fold_keeps_gep_with_other_uses()
    test_symbolize_rodata_small_table_not_folded()
    test_sysv_internal_callee_binding_and_fix2_projection()
    test_sysv_binding_fallback_without_register_names()
    test_decide_unified_ptr_to_void()
    test_decide_unified_never_zeroes_demanded_void_return()
    test_apply_gt_wrapper_ptr_to_void()
    test_demanded_alloca_trunc_trace()
    test_demanded_alloca_escape_multiple_store_and_full_use()
    test_demanded_transitive_callee_param_width()
    test_demanded_vector_strmode_width_16_positive()
    test_demanded_vector_const_negative_high_bit_and_unknown_lanes()
    test_demanded_extractelement_unknown_index_and_unknown_width()
    test_demanded_select_condition_mask_one_b1()
    test_demanded_vector_and_metadata_and_const_b2()
    test_analyze_demanded_alloca_end_to_end()
    test_demanded_bits_ret_demand_mask()
    test_analyze_demanded_linked_filter_positive_negative()
    test_analyze_demanded_transitive_dead_return()
    test_analyze_demanded_transitive_negative_observable_sinks()
    test_analyze_demanded_transitive_negative_exported_or_addrtaken_b()
    test_fix2_width_projection_zext_and_mask()
    test_fix2_width_negative_cases()
    test_fix2_width_small_demanded_width_projection()
    test_merge_demanded_param_width_entries()
    test_relro_got_function_load_fold_positive_and_negative()
    test_const_fnptr_global_load_fold_positive_and_v2c_align()
    test_const_fnptr_global_load_fold_negative_guards()
    test_const_fnptr_global_load_fold_ssa_token_boundary()
    test_non_callee_external_fnptr_ref_emits_gt_decl()
    test_non_callee_fnptr_ref_skips_defined_or_global()
    test_parse_relro_got_function_slots_real_elf()
    test_gt_tail_inline_positive_tail_and_plain_call()
    test_gt_tail_inline_negative_tgt_still_calls()
    test_gt_tail_inline_negative_no_definition_and_conflicts()
    test_gt_tail_inline_negative_vararg_recursive_budget_sig()
    test_gt_tail_inline_global_rename_on_conflict()
    test_gt_tail_inline_from_bc_paths()
    test_sig_aggregate_return_align_c3()
    test_global_i1_load_i8_normalized_c4()
    test_global_i1_multi_globals_unique_temps_c4()
    test_sig_float_int_bridge_c5()
    test_sysv_xmm_float_slot_binding_c5()
    test_strip_compiler_suffix_common_and_stacked()
    test_parse_readelf_symtab_block_strict()
    test_extract_linked_funcs_symtab_object_and_dynsym_only()
    test_analyze_demanded_linked_data_only_tu_address_taken()
    test_analyze_demanded_same_name_static_multiple_tus()
    test_demanded_pointer_return_uses_full_64bit_mask()
    test_demanded_store_and_load_address_sinks()
    test_demanded_multi_store_alloca_and_modifiers()
    test_demanded_indirect_call_and_inline_asm_all_ssa_sinks()
    test_analyze_demanded_transitive_recursive_cycle_terminates()
    test_canonicalize_one_pair_meta_passthrough()
    test_split_stack_slots_forget_created_slice_and_unknown_escape_bugfix()
    test_split_stack_slots_gid_to_str_slice_alignment()
    test_split_stack_slots_negative_multi_offset_and_known_escape()
    test_split_stack_slots_negative_crossing_and_oob()
    test_split_stack_slots_negative_dynamic_gep()
    test_split_stack_slots_negative_gt_oracle_and_frame_size()
    test_split_stack_slots_load_slice_positive()
    test_split_stack_slots_loop_carried_phi_gep_terminates()
    test_split_stack_slots_finite_phi_branch_merge_still_splits()
    test_split_stack_slots_alias_escape_protection()
    test_split_stack_slots_indirect_and_unknown_escape_protection()
    test_parse_gt_escaped_alloca_nonzero_offset_and_alias_reject()
    test_parse_gt_escaped_alloca_conservative_escape_and_special_alloca()
    test_parse_gt_escaped_alloca_default_align_and_target_align_guard()
    test_type_size_and_default_int_align()
    test_plan_escaping_slice_outside_overlap_and_align()
    test_split_stack_slots_nusw_nuw_gep()
    test_split_stack_slots_quotearg_char_mem_shaped_align_raise()
    test_split_stack_slots_quotearg_like_align_negative_guards()
    test_split_stack_slots_alignment_counterexamples_a_b_c_d()
    test_plan_escaping_slice_rejects_store_align_above_root_align()
    test_plan_escaping_slice_rejects_store_align_off_misaligned()
    test_plan_escaping_slice_rejects_extreme_align()
    test_plan_escaping_slice_rejects_rebased_store_load_align_misaligned()
    test_plan_escaping_slice_rejects_gt_initial_align_above_max_slice_align()
    test_plan_escaping_slice_ptrtoint_dead_local_store_positive()
    test_plan_escaping_slice_ptrtoint_negative_guards()
    test_split_stack_slots_multi_escaping_slice_distinct_geoms_positive()
    test_split_stack_slots_multi_escaping_slice_uniform_geometry_positive()
    test_split_stack_slots_multi_escaping_slice_overlap_negative()
    test_split_stack_slots_multi_escaping_slice_crossing_negative()
    test_split_stack_slots_multi_escaping_slice_ambiguous_match_negative()
    test_split_stack_slots_multi_escaping_slice_alignment_negative()
    test_c1_integer_immediates_not_symbolized()
    test_c1_real_ptr_arg_and_pointer_store_symbolized()
    test_c1_stack_split_constant_ptrtoint_no_false_taint()
    test_c3_named_object_outranks_short_gt_const()
    test_b1_unknown_object_does_not_outrank_gt_const()
    test_b1_known_gt_or_lifted_global_object_wins_over_gt_const()
    test_b2_phi_literals_use_shared_integer_filter()
    test_b3_level_b_and_byval_unaligned_calls_symbolize_literals()
    test_b4_one_byte_gt_constants_and_longer_precedence()
    test_gt_noreturn_body_inference_positive_c2()
    test_gt_noreturn_body_inference_negative_c2()
    test_gt_noreturn_error_conditional_return_negative_c2()
    test_gt_noreturn_header_attr_strict_positive_c2()
    test_gt_noreturn_attr_spoof_and_callsite_negative_c2()
    test_noreturn_inline_asm_naked_guards_c2()
    test_gt_noreturn_worklist_chain_c2()
    test_gt_noreturn_inference_from_bc_c2()
    test_sync_noreturn_declares_bilateral_c2()
    test_sync_noreturn_declares_mixed_single_side_c2()
    test_sync_noreturn_declares_one_side_existing_c2()
    test_sync_noreturn_declares_comment_and_token_accuracy_c2()
    test_metadata_name_charset_strip_text_and_generic_line()
    test_cache_a1_shared_bitcode_disassembly_and_bundle()
    test_cache_a2_verify_shared_format_flags_and_timeout()
    test_cache_a3_text_memoization_isolation_and_mutability()
    test_cache_a4_bc_noreturn_failure_not_cached()
    test_cache_a5_bc_analysis_opt_failure_not_cached()
    test_cache_a6_bc_file_and_tool_invalidation()
    test_cache_a7_verify_cached_message_stable_path()
    print("sem_equiv_canonicalize_test: all tests passed")


def load_tests(loader, tests, pattern):
    """Allow ``python3 -m unittest tests/sem_equiv_canonicalize_test.py``
    to discover the script-style ``test_*`` functions as well."""
    suite = unittest.TestSuite()
    for name, obj in sorted(globals().items()):
        if name.startswith("test_") and callable(obj):
            suite.addTest(unittest.FunctionTestCase(obj, description=name))
    return suite
