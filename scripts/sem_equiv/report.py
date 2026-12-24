#!/usr/bin/env python3
"""Report writers for one binary's semantic-equivalence run.

``build_report`` merges alignment counts, per-pair canonicalization
metas and Alive2 cascade results into one document;
``render_markdown`` renders it human-readably (every NEQ function with
name, address, category and the Alive2 diagnostic excerpt);
``write_report`` persists ``sem_equiv.json`` + ``sem_equiv.md``.
"""

import json
import os
import pathlib

TOOL_NAME = "native-sem-equiv-verify"
TOOL_VERSION = "1.0.0"


def _status_for(meta, alive):
    if meta.get("status") == "SKIP_COMPLEX_ABI":
        return "SKIP_COMPLEX_ABI"
    if meta.get("status") == "VERIFY_FAIL":
        return "VERIFY_FAIL"
    if alive is None:
        return "ERROR"
    if alive.get("status") == "UNSUPPORTED_OR_ERROR":
        return "ERROR"
    return alive.get("status", "ERROR")


def build_report(inputs, config, alignment_counts, pair_metas,
                 alive_results, wall_seconds_total=0.0):
    """Merge one run's artefacts into the sem_equiv report document."""
    alive_by_id = {r["id"]: r for r in alive_results or []}
    functions = []
    for meta in pair_metas or []:
        alive = alive_by_id.get(meta.get("pair_dir_name"))
        status = _status_for(meta, alive)
        excerpt = (alive or {}).get("counterexample_excerpt", "") or ""
        functions.append({
            "gt_name": meta.get("gt_name"),
            "lifted_name": meta.get("lifted_name"),
            "addr": meta.get("addr"),
            "size": meta.get("size"),
            "pair_dir_name": meta.get("pair_dir_name"),
            "status": status,
            "alive_status": (alive or {}).get("status"),
            "category": (alive or {}).get("category") if alive else None,
            "seconds": (alive or {}).get("seconds") if alive else None,
            "seconds_stage1": (alive or {}).get("seconds_stage1") if alive else None,
            "seconds_stage2": (alive or {}).get("seconds_stage2") if alive else None,
            "via_tgt_asm": bool((alive or {}).get("via_tgt_asm", False)),
            "trigger_stage2": bool((alive or {}).get("trigger_stage2", False)),
            "stage1_status": ((alive or {}).get("stage1") or {}).get("status") if alive else None,
            "stage2_status": ((alive or {}).get("stage2") or {}).get("status") if alive else None,
            "error_line": (alive or {}).get("error_line", "") if alive else "",
            "counterexample_excerpt": excerpt,
            "counterexample": excerpt,
            "detail": (alive or {}).get("detail", "") if alive else "",
            "skip_reason": meta.get("skip_reason"),
            "canon_level": meta.get("canon_level"),
            "v2_level": meta.get("v2_level"),
            "v2b_level": meta.get("v2b_level"),
            "v2c_level": meta.get("v2c_level"),
            "relaxed_ret": meta.get("relaxed_ret"),
            "over_pruned_ret": bool(meta.get("over_pruned_ret", False)),
            "unified_ret": meta.get("unified_ret"),
            "demanded_ret": meta.get("demanded_ret"),
            "demanded_width": meta.get("demanded_width"),
            "verify": meta.get("verify", {}),
            "gt_bc_path": meta.get("gt_bc_path"),
            "cu_file": meta.get("cu_file"),
        })
    # Stable, address-ordered presentation.
    def _addr_key(fn):
        try:
            return int(str(fn.get("addr") or "0"), 16)
        except ValueError:
            return 0
    functions.sort(key=lambda f: (_addr_key(f), f.get("gt_name") or ""))

    def _count(pred):
        return sum(1 for f in functions if pred(f))

    summary = {
        "matched": (alignment_counts or {}).get("matched", len(functions)),
        "ready": _count(lambda f: f["status"] not in ("SKIP_COMPLEX_ABI", "VERIFY_FAIL")),
        "skip_complex_abi": _count(lambda f: f["status"] == "SKIP_COMPLEX_ABI"),
        "eq": _count(lambda f: f["status"] == "EQ"),
        "neq": _count(lambda f: f["status"] == "NEQ"),
        "timeout": _count(lambda f: f["status"] == "TIMEOUT"),
        "error": _count(lambda f: f["status"] == "ERROR"),
        "VERIFY_FAIL": _count(lambda f: f["status"] == "VERIFY_FAIL"),
        "verify_fail": _count(lambda f: f["status"] == "VERIFY_FAIL"),
        "relaxed_ret_count": _count(lambda f: f.get("relaxed_ret") is not None),
        "over_pruned_ret_count": _count(lambda f: bool(f.get("over_pruned_ret"))),
        "cascade_triggered": _count(lambda f: bool(f.get("trigger_stage2"))),
        "rescued_eq_via_tgt_asm": _count(lambda f: bool(f.get("via_tgt_asm"))),
        "cache_hits": sum(
            1 for r in (alive_results or [])
            if isinstance(r, dict) and r.get("cached") is True),
        "wall_seconds_total": round(float(wall_seconds_total or 0.0), 3),
    }
    doc = {
        "tool": TOOL_NAME,
        "version": TOOL_VERSION,
        "inputs": dict(inputs or {}),
        "config": dict(config or {}),
        "summary": summary,
        # Mirrored at top level for simple consumers.
        "matched": summary["matched"],
        "ready": summary["ready"],
        "skip_complex_abi": summary["skip_complex_abi"],
        "eq": summary["eq"],
        "neq": summary["neq"],
        "timeout": summary["timeout"],
        "error": summary["error"],
        "VERIFY_FAIL": summary["VERIFY_FAIL"],
        "verify_fail": summary["verify_fail"],
        "relaxed_ret_count": summary["relaxed_ret_count"],
        "over_pruned_ret_count": summary["over_pruned_ret_count"],
        "alignment_counts": dict(alignment_counts or {}),
        "functions": functions,
        "per_function": functions,
    }
    return doc


def _excerpt_for(fn):
    text = (fn.get("counterexample_excerpt") or "").strip()
    if not text:
        text = (fn.get("error_line") or fn.get("detail") or "").strip()
    return text


def render_markdown(doc):
    s = doc["summary"]
    cfg = doc.get("config", {})
    inp = doc.get("inputs", {})
    lines = []
    lines.append("# Function-level semantic equivalence (Alive2 cascade)")
    lines.append("")
    lines.append(f"- tool: `{doc.get('tool','')}` v{doc.get('version','')}")
    for key in ("lifted", "debug_elf", "stripped_elf", "gt_manifest", "gt_bc"):
        if inp.get(key):
            lines.append(f"- {key}: `{inp[key]}`")
    lines.append(f"- alive_tv: `{cfg.get('alive_tv','')}`")
    lines.append(f"- smt_to_ms: {cfg.get('smt_to_ms')}  wall_timeout_sec: "
                 f"{cfg.get('wall_timeout_sec')}  unroll: {cfg.get('unroll')}  "
                 f"cascade_tgt_asm: {cfg.get('cascade_tgt_asm')}  "
                 f"workers: {cfg.get('workers')}")
    lines.append(f"- total wall seconds: {s.get('wall_seconds_total')}  "
                 f"cache_hits: {s.get('cache_hits', 0)}")
    lines.append("")
    lines.append("## Summary")
    lines.append("")
    lines.append("| metric | count |")
    lines.append("|---|---:|")
    for key in ("matched", "ready", "skip_complex_abi", "eq", "neq",
                "timeout", "error", "VERIFY_FAIL", "relaxed_ret_count",
                "over_pruned_ret_count", "cascade_triggered",
                "rescued_eq_via_tgt_asm", "cache_hits"):
        lines.append(f"| {key} | {s.get(key, 0)} |")
    lines.append("")
    neqs = [f for f in doc["functions"] if f["status"] == "NEQ"]
    lines.append(f"## NEQ functions ({len(neqs)})")
    lines.append("")
    if not neqs:
        lines.append("(none — no NEQ functions)")
        lines.append("")
    for fn in neqs:
        via = " (via tgt_asm)" if fn.get("via_tgt_asm") else ""
        lines.append(f"### `{fn.get('gt_name')}` @ {fn.get('addr')} "
                     f"— category: `{fn.get('category')}`{via}")
        lines.append("")
        lines.append(f"- gt_name: `{fn.get('gt_name')}`")
        lines.append(f"- lifted_name: `{fn.get('lifted_name')}`")
        lines.append(f"- addr: `{fn.get('addr')}`")
        lines.append(f"- category: `{fn.get('category')}`")
        lines.append(f"- seconds: {fn.get('seconds')}")
        if fn.get("stage1_status"):
            lines.append(f"- stage1 (default): {fn.get('stage1_status')}  "
                         f"stage2 (tgt_asm): {fn.get('stage2_status')}")
        excerpt = _excerpt_for(fn)
        if fn.get("error_line"):
            lines.append(f"- error: {fn['error_line']}")
        if excerpt:
            lines.append("")
            lines.append("Alive2 diagnostic / counterexample excerpt:")
            lines.append("")
            lines.append("```")
            lines.append(excerpt[:1200])
            lines.append("```")
        lines.append("")
    lines.append("## All functions")
    lines.append("")
    lines.append("| gt_name | lifted_name | addr | status | category | seconds | via tgt_asm |")
    lines.append("|---|---|---|---|---|---:|---|")
    for fn in doc["functions"]:
        lines.append(
            f"| {fn.get('gt_name')} | {fn.get('lifted_name')} | {fn.get('addr')} | "
            f"{fn.get('status')} | {fn.get('category') or ''} | "
            f"{fn.get('seconds') if fn.get('seconds') is not None else ''} | "
            f"{'yes' if fn.get('via_tgt_asm') else ''} |")
    lines.append("")
    skipped = [f for f in doc["functions"]
               if f["status"] in ("SKIP_COMPLEX_ABI", "VERIFY_FAIL", "ERROR")]
    if skipped:
        lines.append("## Skipped / failed canonicalization")
        lines.append("")
        for fn in skipped:
            lines.append(f"- `{fn.get('gt_name')}` @ {fn.get('addr')} — "
                         f"{fn['status']}: {fn.get('skip_reason') or fn.get('category') or ''}")
        lines.append("")
    return "\n".join(lines) + "\n"


def write_report(out_dir, doc):
    """Write ``sem_equiv.json`` and ``sem_equiv.md`` (atomic JSON)."""
    out_dir = pathlib.Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    json_path = out_dir / "sem_equiv.json"
    md_path = out_dir / "sem_equiv.md"
    tmp = json_path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(doc, indent=1, ensure_ascii=False) + "\n")
    tmp.replace(json_path)
    md_path.write_text(render_markdown(doc))
    return str(json_path), str(md_path)
