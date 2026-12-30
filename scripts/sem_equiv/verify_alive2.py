#!/usr/bin/env python3
"""Alive2 two-stage cascade verifier for canonicalized function pairs.

Stage 1 (default mode, always run): ``alive-tv --disable-undef-input
--disable-poison-input --smt-to=<ms> --src-unroll=<n> --tgt-unroll=<n>``.
Stage 2 (only when Stage 1 returns NEQ and the cascade is enabled):
the same flags plus ``--tgt-is-asm``.  If Stage 2 proves EQ the final
status is EQ via ``tgt_asm``; otherwise the final status is the
Stage-2 status.  TIMEOUT/ERROR from Stage 1 are final (asm mode cannot
rescue a proof that merely ran out of budget).

Pairs run in a process pool (``workers``).  Every completed pair is
written to an atomic JSON checkpoint (tmp file + rename); passing
``resume=True`` with the same checkpoint path skips already-verified
pairs whose config fingerprint matches.
"""

import concurrent.futures
import hashlib
import json
import os
import pathlib
import re
import subprocess
import sys
import threading
import time


def trunc(s, n=700):
    s = (s or "").replace("\r", "")
    s = re.sub(r"\n{3,}", "\n\n", s.strip())
    if len(s) > n:
        s = s[:n] + " ...[truncated]"
    return s


def write_json_atomic(path, obj):
    path = pathlib.Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_text(json.dumps(obj, indent=1, ensure_ascii=False))
    tmp.replace(path)


def _alive_tv_identity(alive_tv):
    """Identity of the alive-tv binary for cache-key fingerprinting."""
    path = os.path.realpath(str(alive_tv))
    try:
        st = os.stat(path)
        return {
            "path": path,
            "st_size": int(st.st_size),
            "st_mtime_ns": int(st.st_mtime_ns),
        }
    except OSError:
        return {"path": str(alive_tv)}


def _normalize_ir_for_cache(ir_bytes: bytes) -> bytes:
    """Strip the volatile leading ``; ModuleID = ...`` line for cache keys.

    Lifted IR may carry a random temp-file path in its module identifier.
    Only the first physical line is stripped when it starts with the
    ``; ModuleID = `` prefix; the rest of the file is never scanned so that
    semantic bytes (multi-line string constants / inline asm) that happen to
    contain ``; ModuleID = `` are preserved.
    """
    if not ir_bytes.startswith(b"; ModuleID = "):
        return ir_bytes
    nl = ir_bytes.find(b"\n")
    if nl < 0:
        return b""
    return ir_bytes[nl + 1:]


def pair_cache_key(gt_name, gt_bytes, lifted_bytes, cfg, alive_tv_id):
    """Deterministic 64-hex key over canonical pair content + config."""
    header = {
        "schema_version": 2,
        "gt_name": gt_name,
        "gt_sha256": hashlib.sha256(
            _normalize_ir_for_cache(gt_bytes)).hexdigest(),
        "lifted_sha256": hashlib.sha256(
            _normalize_ir_for_cache(lifted_bytes)).hexdigest(),
        "alive_tv_id": alive_tv_id,
        "smt_to_ms": int(cfg["smt_to_ms"]),
        "wall_timeout_sec": int(cfg["wall_timeout_sec"]),
        "unroll": int(cfg["unroll"]),
        "cascade_tgt_asm": bool(cfg.get("cascade_tgt_asm", True)),
    }
    blob = json.dumps(header, sort_keys=True, separators=(",", ":"),
                      ensure_ascii=False).encode("utf-8")
    return hashlib.sha256(blob).hexdigest()


def _pair_cache_path(cache_dir, key):
    return pathlib.Path(cache_dir) / key[:2] / f"{key}.json"


def _load_pair_cache(cache_dir, key, rec):
    path = _pair_cache_path(cache_dir, key)
    try:
        doc = json.loads(path.read_text())
    except Exception:
        return None
    if not isinstance(doc, dict) or doc.get("cache_key") != key:
        return None
    if doc.get("schema_version") != 2:
        return None
    if not isinstance(doc.get("stage1"), dict):
        return None
    return {
        "id": rec["id"],
        "gt_name": rec["gt_name"],
        "lifted_name": rec.get("lifted_name"),
        "addr": rec.get("addr"),
        "status": doc.get("status"),
        "final_label": doc.get("final_label"),
        "via_tgt_asm": bool(doc.get("via_tgt_asm", False)),
        "trigger_stage2": bool(doc.get("trigger_stage2", False)),
        "category": doc.get("category"),
        "detail": doc.get("detail", ""),
        "error_line": doc.get("error_line", ""),
        "counterexample_excerpt": doc.get("counterexample_excerpt", ""),
        "alive": doc.get("alive", {}),
        "stage1": doc.get("stage1"),
        "stage2": doc.get("stage2"),
        "cached": True,
        "seconds": 0.0,
        "seconds_stage1": 0.0,
        "seconds_stage2": 0.0 if doc.get("stage2") is not None else None,
        "cached_original_seconds": doc.get("seconds", 0.0),
    }


def _write_pair_cache(cache_dir, key, final):
    if final.get("category") == "alive_invocation_failed":
        return
    path = _pair_cache_path(cache_dir, key)
    tmp = None
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        doc = {
            "cache_key": key,
            "schema_version": 2,
            "status": final.get("status"),
            "final_label": final.get("final_label"),
            "via_tgt_asm": bool(final.get("via_tgt_asm", False)),
            "trigger_stage2": bool(final.get("trigger_stage2", False)),
            "category": final.get("category"),
            "detail": final.get("detail", ""),
            "error_line": final.get("error_line", ""),
            "counterexample_excerpt": final.get("counterexample_excerpt", ""),
            "alive": final.get("alive", {}),
            "stage1": final.get("stage1"),
            "stage2": final.get("stage2"),
            "seconds": final.get("seconds", 0.0),
        }
        tmp = path.parent / (
            f"{key}.json.tmp.{os.getpid()}.{threading.get_ident()}")
        tmp.write_text(json.dumps(doc, indent=1, ensure_ascii=False))
        os.replace(tmp, path)
    except Exception:
        # Cache writes are best-effort; concurrent writers/readers must
        # never turn a benign race into a verification failure.
        if tmp is not None:
            try:
                tmp.unlink()
            except OSError:
                pass


def categorize(output, lifted_text):
    """Classify a NEQ/ERROR alive-tv output into a stable bucket."""
    o = output or ""
    o_clean = re.sub(r"^\s*\d+ (correct|incorrect|failed-to-prove|Alive2 errors).*$\n",
                     "", o, flags=re.M)
    low = o_clean.lower()
    if "don't have the same return domain" in low or "do not have the same return domain" in low:
        return "return_domain_mismatch"
    if "value mismatch" in low:
        return "value_mismatch_counterexample"
    if "parameter attributes not refined" in low:
        return "parameter_attributes_not_refined"
    if "unsupported" in low:
        return "unsupported_intrinsic_or_instruction"
    m = re.search(r"Function @([\w.$-]+) triggered UB", o_clean)
    trig = m.group(1) if m else ""
    if trig:
        if trig.endswith("_lifted") or trig.endswith("_orig"):
            return "wrapper_not_inlined"
        if "inttoptr" in lifted_text or "ptrtoint" in lifted_text:
            return "provenance_inttoptr_external_signature"
        return "external_call_ub"
    if "source is more defined than target" in low:
        return "target_more_undefined"
    if "target is more defined" in low:
        return "source_more_undefined"
    if "memory" in low and ("mismatch" in low or "different" in low):
        return "memory_mismatch"
    if "timeout" in low or "failed to prove" in low:
        return "smt_failed_to_prove"
    if "more defined" in low:
        return "undefined_behavior_exploitation"
    if "doesn't verify" in low or "doesnt verify" in low:
        return "counterexample_other"
    return "other"


def first_error_line(output):
    for line in (output or "").splitlines():
        s = line.strip()
        if s.startswith("ERROR:") or "Transformation doesn't verify" in s \
                or "Transformation seems to be correct" in s:
            return s
    return ""


def stage_flags(smt_to_ms, unroll, tgt_is_asm=False):
    flags = ["--disable-undef-input", "--disable-poison-input",
             f"--smt-to={int(smt_to_ms)}",
             f"--src-unroll={int(unroll)}", f"--tgt-unroll={int(unroll)}"]
    if tgt_is_asm:
        flags.append("--tgt-is-asm")
    return flags


def run_stage(alive_tv, gt_path, tgt_path, func, flags, timeout, lifted_text):
    """Run one alive-tv stage; returns a stage record dict."""
    cmd = [alive_tv] + list(flags) + [f"--func={func}", str(gt_path), str(tgt_path)]
    rec = {
        "status": "UNSUPPORTED_OR_ERROR", "category": "unparsed_output",
        "detail": "", "error_line": "", "counterexample_excerpt": "",
        "alive": {}, "seconds": 0.0, "exit_code": None, "flags": list(flags),
    }
    t0 = time.time()
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
        out = (r.stdout or "") + (r.stderr or "")
        rec["exit_code"] = r.returncode
    except subprocess.TimeoutExpired as e:
        raw = e.stdout or b""
        out = raw.decode(errors="ignore") if isinstance(raw, bytes) else (raw or "")
        rec["status"] = "TIMEOUT"
        rec["category"] = "wall_timeout"
        rec["detail"] = trunc(out, 400) or f"alive-tv exceeded {timeout}s wall timeout"
        rec["seconds"] = round(time.time() - t0, 3)
        return rec
    except Exception as exc:  # e.g. alive-tv binary missing/unexecutable
        rec["status"] = "UNSUPPORTED_OR_ERROR"
        rec["category"] = "alive_invocation_failed"
        rec["detail"] = trunc(repr(exc), 700)
        rec["error_line"] = f"ERROR: failed to run alive-tv: {exc}"
        rec["seconds"] = round(time.time() - t0, 3)
        return rec
    counts = {}
    for key, pat in [("correct", r"(\d+) correct transformations"),
                     ("incorrect", r"(\d+) incorrect transformations"),
                     ("failed_to_prove", r"(\d+) failed-to-prove transformations"),
                     ("errors", r"(\d+) Alive2 errors")]:
        m = re.search(pat, out)
        counts[key] = int(m.group(1)) if m else 0
    rec["alive"] = counts
    rec["error_line"] = first_error_line(out)
    crashed = (rec["exit_code"] is not None and rec["exit_code"] < 0) \
        or "Segmentation fault" in out or "Please report this bug" in out \
        or "PLEASE submit a bug report" in out
    if crashed and counts.get("correct", 0) == 0 and counts.get("incorrect", 0) == 0 \
            and counts.get("failed_to_prove", 0) == 0:
        rec["status"] = "UNSUPPORTED_OR_ERROR"
        rec["category"] = "alive_crash"
        rec["error_line"] = "ERROR: Alive2 crashed (signal)"
        am = re.search(r"([\w/$]+\.cpp:\d+:.*Assertion.*)", out)
        rec["detail"] = trunc(am.group(1) if am else "\n".join(
            l.strip() for l in out.splitlines() if "ERROR" in l or "alive-tv" in l), 700)
    elif counts.get("correct", 0) >= 1 and counts.get("incorrect", 0) == 0 \
            and counts.get("failed_to_prove", 0) == 0 and counts.get("errors", 0) == 0:
        rec["status"] = "EQ"
        rec["category"] = "proved_correct"
    elif counts.get("incorrect", 0) >= 1:
        rec["status"] = "NEQ"
        rec["category"] = categorize(out, lifted_text)
        excerpt, grab = [], False
        for ln in out.splitlines():
            if ln.strip().startswith("ERROR:"):
                grab = True
            if grab:
                excerpt.append(ln.rstrip())
            if len(excerpt) > 28:
                break
        rec["counterexample_excerpt"] = trunc("\n".join(excerpt), 1200)
    elif counts.get("errors", 0) >= 1:
        rec["status"] = "UNSUPPORTED_OR_ERROR"
        rec["category"] = categorize(out, lifted_text)
        rec["detail"] = trunc("\n".join(
            l.strip() for l in out.splitlines() if "ERROR" in l), 600)
    elif counts.get("failed_to_prove", 0) >= 1:
        rec["status"] = "TIMEOUT"
        rec["category"] = "smt_failed_to_prove"
        rec["detail"] = trunc(out[-800:], 800)
    elif "Transformation seems to be correct" in out:
        rec["status"] = "EQ"
        rec["category"] = "proved_correct"
    elif "Transformation doesn't verify" in out:
        rec["status"] = "NEQ"
        rec["category"] = categorize(out, lifted_text)
    else:
        rec["category"] = categorize(out, lifted_text) or "unparsed_output"
        if rec["category"] == "other":
            rec["category"] = "unparsed_output"
        rec["detail"] = trunc(out[-800:], 800)
    rec["seconds"] = round(time.time() - t0, 3)
    return rec


def _run_one(task):
    """Worker: verify one pair through the cascade.  Top-level so it is
    picklable for ProcessPoolExecutor."""
    rec, cfg = task
    alive_tv = cfg["alive_tv"]
    cascade = bool(cfg.get("cascade_tgt_asm", True))
    timeout = cfg["wall_timeout_sec"]
    flags1 = stage_flags(cfg["smt_to_ms"], cfg["unroll"], tgt_is_asm=False)
    flags2 = stage_flags(cfg["smt_to_ms"], cfg["unroll"], tgt_is_asm=True)
    cache_dir = cfg.get("cache_dir")
    cache_key = None
    if cache_dir:
        try:
            gt_bytes = pathlib.Path(rec["gt_path"]).read_bytes()
            lifted_bytes = pathlib.Path(rec["lifted_path"]).read_bytes()
            alive_tv_id = _alive_tv_identity(alive_tv)
            cache_key = pair_cache_key(
                rec["gt_name"], gt_bytes, lifted_bytes, cfg, alive_tv_id)
            hit = _load_pair_cache(cache_dir, cache_key, rec)
            if hit is not None:
                return hit
        except OSError:
            cache_key = None
    lifted_text = ""
    try:
        lifted_text = pathlib.Path(rec["lifted_path"]).read_text(errors="ignore")
    except OSError:
        pass
    s1 = run_stage(alive_tv, rec["gt_path"], rec["lifted_path"],
                   rec["gt_name"], flags1, timeout, lifted_text)
    s2 = None
    final = s1
    via_asm = False
    if cascade and s1["status"] == "NEQ":
        s2 = run_stage(alive_tv, rec["gt_path"], rec["lifted_path"],
                       rec["gt_name"], flags2, timeout, lifted_text)
        final = s2
        via_asm = (s2["status"] == "EQ")
    total = s1["seconds"] + (s2["seconds"] if s2 else 0.0)
    result = {
        "id": rec["id"],
        "gt_name": rec["gt_name"],
        "lifted_name": rec.get("lifted_name"),
        "addr": rec.get("addr"),
        "status": final["status"],
        "final_label": "EQ (via tgt_asm)" if via_asm else final["status"],
        "via_tgt_asm": via_asm,
        "trigger_stage2": s2 is not None,
        "category": final["category"],
        "detail": final.get("detail", ""),
        "error_line": final.get("error_line", ""),
        "counterexample_excerpt": final.get("counterexample_excerpt", ""),
        "alive": final.get("alive", {}),
        "stage1": s1,
        "stage2": s2,
        "seconds": round(total, 3),
        "seconds_stage1": s1["seconds"],
        "seconds_stage2": s2["seconds"] if s2 else None,
        "cached": False,
    }
    if cache_dir and cache_key:
        _write_pair_cache(cache_dir, cache_key, result)
    return result


def _fingerprint(cfg):
    return {
        "alive_tv": cfg["alive_tv"],
        "smt_to_ms": cfg["smt_to_ms"],
        "wall_timeout_sec": cfg["wall_timeout_sec"],
        "unroll": cfg["unroll"],
        "cascade_tgt_asm": bool(cfg.get("cascade_tgt_asm", True)),
    }


def _load_checkpoint(path, fingerprint, wanted_ids):
    done = {}
    try:
        doc = json.loads(pathlib.Path(path).read_text())
    except Exception:
        return done
    if not isinstance(doc, dict) or doc.get("fingerprint") != fingerprint:
        return done
    for r in doc.get("results", []):
        if isinstance(r, dict) and r.get("id") in wanted_ids and "stage1" in r:
            done[r["id"]] = r
    return done


def run_cascade(records, alive_tv, workers=8, smt_to_ms=15000,
                wall_timeout_sec=30, unroll=2, cascade_tgt_asm=True,
                checkpoint_path=None, resume=False, cache_dir=None):
    """Verify every record (dicts with id/gt_name/lifted_name/addr/
    gt_path/lifted_path).  Returns result dicts sorted by id.

    With ``checkpoint_path`` set, progress is persisted atomically
    after every completed pair.  ``resume=True`` reuses a checkpoint
    with a matching config fingerprint.

    With ``cache_dir`` set, pair results are cached by canonical
    content + config + alive-tv identity in ``<cache_dir>/<key[:2]>/``
    and reused across cases sharing the same cache directory.
    """
    cfg = {
        "alive_tv": str(alive_tv),
        "workers": int(workers),
        "smt_to_ms": int(smt_to_ms),
        "wall_timeout_sec": int(wall_timeout_sec),
        "unroll": int(unroll),
        "cascade_tgt_asm": bool(cascade_tgt_asm),
        "cache_dir": str(cache_dir) if cache_dir else None,
    }
    fingerprint = _fingerprint(cfg)
    wanted = {r["id"] for r in records}
    done = {}
    if resume and checkpoint_path:
        done = _load_checkpoint(checkpoint_path, fingerprint, wanted)
    results = dict(done)
    todo = [r for r in records if r["id"] not in done]
    if todo:
        print(f"alive2 cascade: {len(records)} pairs, todo={len(todo)} "
              f"resumed={len(done)} workers={cfg['workers']} "
              f"smt_to={cfg['smt_to_ms']}ms wall={cfg['wall_timeout_sec']}s "
              f"unroll={cfg['unroll']} cascade={cfg['cascade_tgt_asm']}",
              flush=True)

        def _absorb(result):
            results[result["id"]] = result
            if checkpoint_path:
                write_json_atomic(checkpoint_path, {
                    "fingerprint": fingerprint,
                    "results": sorted(results.values(), key=lambda x: x["id"]),
                })

        if cfg["workers"] <= 1 or len(todo) == 1:
            for rec in todo:
                _absorb(_run_one((rec, cfg)))
        else:
            with concurrent.futures.ProcessPoolExecutor(
                    max_workers=cfg["workers"]) as ex:
                futs = {ex.submit(_run_one, (rec, cfg)): rec for rec in todo}
                for fut in concurrent.futures.as_completed(futs):
                    _absorb(fut.result())
    if cfg.get("cache_dir"):
        cache_hits = sum(1 for r in results.values()
                         if r.get("cached") is True)
        print(f"alive2 cascade: cache_hits={cache_hits} "
              f"total={len(results)}", flush=True)
    return sorted(results.values(), key=lambda x: x["id"])
