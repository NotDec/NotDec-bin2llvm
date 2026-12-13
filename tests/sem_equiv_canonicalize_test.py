#!/usr/bin/env python3

"""Unit tests for sem_equiv canonicalize indirect-call and synthetic
.rodata jump-table handling (``scripts/sem_equiv/canonicalize.py``).

Soundness invariants covered here: indirect calls are aligned to a
GT signature only when the match is unique and ABI-compatible --
arguments are never fabricated or dropped, ambiguous/mismatched
calls stay untouched -- and synthetic .rodata tables referenced via
``add %idx, BASE`` are materialized over their full span (bounded by
the next .rodata object / section end), including embedded NUL and
negative-offset entries.
"""

from __future__ import annotations

import re
import struct
import sys
import types
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from sem_equiv import canonicalize  # noqa: E402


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
    # GT arity 2 vs lifted arity 1 and 3: never fabricate the missing
    # argument and never drop the live extra argument.
    gt = """
define void @f(ptr %0, ptr %1, ptr %2) {
  call void %2(ptr %0, ptr %1)
  ret void
}
"""
    for line in ("  call void %fp(i64 %x)",
                 "  call void %fp(i64 %x, i64 %y, i64 %z)"):
        ctx = make_ctx(gt)
        ctx._current_body_lines = [line, "  ret void"]
        text = joined(ctx.transform_indirect_call_line(line, set()))
        assert line.strip() in text
        assert "null" not in text.split("call void %fp(")[1].split(")")[0]
        assert ctx.stats["indirect_calls_aligned"] == 0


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
    assert "store ptr %0, ptr %slot" in out
    assert "store i64 %w, ptr %slot" not in out

    # A non-ptrtoint store to the same slot disqualifies the lift.
    text2 = text.replace("  %v = load i64, ptr %slot, align 8",
                         "  store i64 0, ptr %slot, align 8\n"
                         "  %v = load i64, ptr %slot, align 8")
    out2, stats2 = canonicalize.apply_ptr_lift(text2)
    assert not stats2.get("fix3_store_lifted")
    assert "store ptr %0, ptr %slot" not in out2

    # An escaping slot use (address passed to a call) disqualifies it.
    text3 = text.replace("  %r = call i32 %fp(ptr %1)",
                         "  call void @use(ptr %slot)\n"
                         "  %r = call i32 %fp(ptr %1)")
    out3, stats3 = canonicalize.apply_ptr_lift(text3)
    assert not stats3.get("fix3_store_lifted")
    assert "store ptr %0, ptr %slot" not in out3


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


if __name__ == "__main__":
    test_indirect_i64_args_to_ptr_return_unchanged()
    test_indirect_i64_to_i32_arg_and_i32_return_to_i64()
    test_indirect_tail_void_ptr_i64()
    test_indirect_return_ptr_to_i64()
    test_indirect_ambiguous_signatures_left_untouched()
    test_indirect_arity_mismatch_left_untouched()
    test_indirect_float_mismatch_left_untouched()
    test_indirect_void_drop_guard()
    test_indirect_alignment_only_at_level_a()
    test_indirect_build_routing()
    test_ptr_lift_store_provenance()
    test_rodata_jump_table_indexed_sizing()
    test_rodata_string_stays_short_but_indexed_spans()
    test_symbolize_rodata_folds_indexed_jump_table_load()
    test_symbolize_rodata_fold_keeps_gep_with_other_uses()
    test_symbolize_rodata_small_table_not_folded()
    print("sem_equiv_canonicalize_test: all tests passed")
