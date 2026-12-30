#!/usr/bin/env python3

"""Unit tests for the B4 cross-case Alive2 pair cache, the optional
``--fast-timeout`` profile, and ``cache_hits`` reporting.
"""

from __future__ import annotations

import importlib.util
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from sem_equiv import report, verify_alive2  # noqa: E402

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


def _stage(status="EQ", category="proved_correct", seconds=0.5, **overrides):
    rec = {
        "status": status,
        "category": category,
        "detail": "",
        "error_line": "",
        "counterexample_excerpt": "",
        "alive": {"correct": 1, "incorrect": 0,
                  "failed_to_prove": 0, "errors": 0}
        if status == "EQ" else {},
        "seconds": seconds,
        "exit_code": 0,
        "flags": [],
    }
    rec.update(overrides)
    return rec


class PairCacheTest(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.root = Path(self._tmp.name)
        self.cache_dir = self.root / "cache"
        self.alive_tv = self.root / "alive-tv"
        self.alive_tv.write_bytes(b"#!/bin/sh\n")
        self.alive_tv.chmod(0o755)
        self.gt_path = self.root / "gt.ll"
        self.lifted_path = self.root / "lifted.ll"
        self.gt_path.write_bytes(b"define i32 @f() { ret i32 1 }\n")
        self.lifted_path.write_bytes(b"define i32 @f() { ret i32 1 }\n")

    def _record(self, rid="FUN_1", gt_name="f", addr="1000",
                gt_path=None, lifted_path=None, lifted_name=None):
        return {
            "id": rid,
            "gt_name": gt_name,
            "lifted_name": lifted_name or f"lifted_{rid}",
            "addr": addr,
            "gt_path": str(gt_path or self.gt_path),
            "lifted_path": str(lifted_path or self.lifted_path),
        }

    def _run(self, records, cache_dir=None, **overrides):
        kwargs = {
            "workers": 1,
            "smt_to_ms": 15000,
            "wall_timeout_sec": 30,
            "unroll": 2,
            "cascade_tgt_asm": True,
            "cache_dir": str(cache_dir or self.cache_dir),
        }
        kwargs.update(overrides)
        return verify_alive2.run_cascade(
            records, str(self.alive_tv), **kwargs)

    def test_hit_across_ids_and_addrs_reuses_result_without_alive_tv(self):
        calls = []

        def fake_run_stage(alive_tv, gt_path, tgt_path, func, flags,
                           timeout, lifted_text):
            calls.append((func, list(flags)))
            return _stage(seconds=1.25)

        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=fake_run_stage):
            first = self._run([self._record("FUN_1", "f", "1000")])
            self.assertEqual(len(calls), 1)
            self.assertFalse(first[0]["cached"])
            self.assertAlmostEqual(first[0]["seconds"], 1.25)
            self.assertEqual(first[0]["final_label"], "EQ")

            second = self._run([{
                **self._record("FUN_999", "f", "deadbeef"),
                "lifted_name": "lifted_other",
            }])
            self.assertEqual(len(calls), 1, "cache hit must skip alive-tv")
            r = second[0]
            self.assertTrue(r["cached"])
            self.assertEqual(r["id"], "FUN_999")
            self.assertEqual(r["addr"], "deadbeef")
            self.assertEqual(r["lifted_name"], "lifted_other")
            self.assertEqual(r["gt_name"], "f")
            self.assertEqual(r["status"], "EQ")
            self.assertEqual(r["final_label"], "EQ")
            self.assertEqual(r["seconds"], 0.0)
            self.assertEqual(r["seconds_stage1"], 0.0)
            self.assertIsNone(r["seconds_stage2"])
            self.assertAlmostEqual(r["cached_original_seconds"], 1.25)
            self.assertTrue(r["stage1"]["status"] == "EQ")

    def test_content_and_config_invalidation(self):
        variants = [
            "gt_bytes",
            "lifted_bytes",
            "gt_name",
            "smt_to_ms",
            "wall_timeout_sec",
            "unroll",
            "cascade_tgt_asm",
            "alive_mtime",
            "alive_size",
        ]
        for variant in variants:
            with self.subTest(variant=variant), \
                    tempfile.TemporaryDirectory() as td:
                root = Path(td)
                gt = root / "gt.ll"
                lifted = root / "lifted.ll"
                alive = root / "alive-tv"
                cache = root / "cache"
                gt.write_bytes(b"gt-base-bytes")
                lifted.write_bytes(b"lifted-base-bytes")
                alive.write_bytes(b"#!/bin/sh\n")
                alive.chmod(0o755)
                rec = {
                    "id": "FUN_1",
                    "gt_name": "f",
                    "lifted_name": "lf",
                    "addr": "1000",
                    "gt_path": str(gt),
                    "lifted_path": str(lifted),
                }
                kwargs = {
                    "workers": 1,
                    "smt_to_ms": 15000,
                    "wall_timeout_sec": 30,
                    "unroll": 2,
                    "cascade_tgt_asm": True,
                    "cache_dir": str(cache),
                }
                calls = []

                def fake_run_stage(*args, **kw):
                    calls.append(1)
                    return _stage(seconds=0.25)

                with mock.patch.object(verify_alive2, "run_stage",
                                       side_effect=fake_run_stage):
                    base = verify_alive2.run_cascade(
                        [dict(rec)], str(alive), **kwargs)
                    self.assertFalse(base[0]["cached"])
                    self.assertEqual(len(calls), 1)

                    if variant == "gt_bytes":
                        gt.write_bytes(b"gt-base-bytez")
                    elif variant == "lifted_bytes":
                        lifted.write_bytes(b"lifted-base-bytez")
                    elif variant == "gt_name":
                        rec["gt_name"] = "g"
                    elif variant == "smt_to_ms":
                        kwargs["smt_to_ms"] = 14000
                    elif variant == "wall_timeout_sec":
                        kwargs["wall_timeout_sec"] = 31
                    elif variant == "unroll":
                        kwargs["unroll"] = 3
                    elif variant == "cascade_tgt_asm":
                        kwargs["cascade_tgt_asm"] = False
                    elif variant == "alive_mtime":
                        st = alive.stat()
                        os.utime(alive, ns=(
                            st.st_atime_ns,
                            st.st_mtime_ns + 5_000_000_000))
                    elif variant == "alive_size":
                        st = alive.stat()
                        alive.write_bytes(b"#!/bin/sh\n# grown\n")
                        os.utime(alive, ns=(st.st_atime_ns,
                                            st.st_mtime_ns))
                    changed = verify_alive2.run_cascade(
                        [dict(rec)], str(alive), **kwargs)
                    self.assertFalse(changed[0]["cached"],
                                     f"{variant} must invalidate cache")
                    self.assertEqual(len(calls), 2,
                                     f"{variant} must re-run alive-tv")

    def test_timeout_is_cached_and_reused(self):
        calls = []

        def fake_run_stage(*args, **kw):
            calls.append(1)
            return _stage(status="TIMEOUT", category="wall_timeout",
                          seconds=2.0, detail="exceeded wall timeout")

        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=fake_run_stage):
            first = self._run([self._record("FUN_1")])
            self.assertFalse(first[0]["cached"])
            self.assertEqual(first[0]["status"], "TIMEOUT")
            second = self._run([self._record("FUN_2", addr="2000")])
            self.assertEqual(len(calls), 1)
            r = second[0]
            self.assertTrue(r["cached"])
            self.assertEqual(r["status"], "TIMEOUT")
            self.assertEqual(r["category"], "wall_timeout")
            self.assertEqual(r["detail"], "exceeded wall timeout")
            self.assertEqual(r["id"], "FUN_2")
            self.assertEqual(r["addr"], "2000")
            self.assertEqual(r["seconds"], 0.0)
            self.assertAlmostEqual(r["cached_original_seconds"], 2.0)

    def test_alive_invocation_failed_is_never_cached(self):
        calls = []

        def fake_run_stage(*args, **kw):
            calls.append(1)
            return _stage(status="UNSUPPORTED_OR_ERROR",
                          category="alive_invocation_failed",
                          error_line="ERROR: failed to run alive-tv")

        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=fake_run_stage):
            first = self._run([self._record("FUN_1")])
            second = self._run([self._record("FUN_2", addr="2000")])
            self.assertEqual(len(calls), 2)
            self.assertFalse(first[0]["cached"])
            self.assertFalse(second[0]["cached"])
            if self.cache_dir.exists():
                self.assertEqual(
                    list(self.cache_dir.rglob("*.json")), [])

    def test_stage2_alive_invocation_failed_is_never_cached(self):
        calls = []

        def fake_run_stage(*args, **kw):
            calls.append(1)
            if len(calls) % 2 == 1:
                return _stage(
                    status="NEQ",
                    category="value_mismatch_counterexample",
                    seconds=0.5, exit_code=1)
            return _stage(
                status="UNSUPPORTED_OR_ERROR",
                category="alive_invocation_failed",
                error_line="ERROR: failed to run alive-tv")

        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=fake_run_stage):
            first = self._run([self._record("FUN_1")])
            second = self._run([self._record("FUN_2", addr="2000")])
        self.assertEqual(len(calls), 4)
        self.assertFalse(first[0]["cached"])
        self.assertTrue(first[0]["trigger_stage2"])
        self.assertEqual(first[0]["category"], "alive_invocation_failed")
        self.assertFalse(second[0]["cached"])
        if self.cache_dir.exists():
            self.assertEqual(list(self.cache_dir.rglob("*.json")), [])

    def test_parallel_workers_share_cache_without_corruption(self):
        log = self.root / "alive_calls.log"
        script = self.root / "fake-alive-tv"
        script.write_text(
            "#!/bin/sh\n"
            f"echo x >> '{log}'\n"
            "echo '1 correct transformations'\n"
            "exit 0\n"
        )
        script.chmod(0o755)
        gt_a = self.root / "a_gt.ll"
        lifted_a = self.root / "a_lifted.ll"
        gt_b = self.root / "b_gt.ll"
        lifted_b = self.root / "b_lifted.ll"
        gt_a.write_bytes(b"define i32 @a() { ret i32 1 }\n")
        lifted_a.write_bytes(b"define i32 @a() { ret i32 1 }\n")
        gt_b.write_bytes(b"define i32 @b() { ret i32 2 }\n")
        lifted_b.write_bytes(b"define i32 @b() { ret i32 2 }\n")
        records = []
        for i in range(4):
            records.append({
                "id": f"A_{i}",
                "gt_name": "a",
                "lifted_name": f"la_{i}",
                "addr": f"{0x1000 + i:x}",
                "gt_path": str(gt_a),
                "lifted_path": str(lifted_a),
            })
            records.append({
                "id": f"B_{i}",
                "gt_name": "b",
                "lifted_name": f"lb_{i}",
                "addr": f"{0x2000 + i:x}",
                "gt_path": str(gt_b),
                "lifted_path": str(lifted_b),
            })
        kwargs = {
            "smt_to_ms": 15000,
            "wall_timeout_sec": 30,
            "unroll": 2,
            "cascade_tgt_asm": True,
            "cache_dir": str(self.cache_dir),
        }
        first = verify_alive2.run_cascade(
            records, str(script), workers=4, **kwargs)
        self.assertEqual(len(first), 8)
        self.assertTrue(all(r["status"] == "EQ" for r in first))
        by_id = {r["id"]: r for r in first}
        self.assertEqual(set(by_id), {r["id"] for r in records})
        json_files = list(self.cache_dir.rglob("*.json"))
        self.assertEqual(len(json_files), 2)
        for path in json_files:
            doc = json.loads(path.read_text())
            self.assertIsInstance(doc, dict)
            self.assertEqual(doc["cache_key"], path.stem)
            self.assertIsInstance(doc["stage1"], dict)
        self.assertEqual(list(self.cache_dir.rglob("*.tmp.*")), [])
        calls_before = len(log.read_text().splitlines())
        self.assertGreaterEqual(calls_before, 1)

        second = verify_alive2.run_cascade(
            records, str(script), workers=4, **kwargs)
        self.assertEqual(len(second), 8)
        self.assertTrue(all(r["cached"] is True for r in second))
        self.assertEqual(len(log.read_text().splitlines()), calls_before)

    def test_alive_tv_identity_fallback_and_stat(self):
        ident = verify_alive2._alive_tv_identity(str(self.alive_tv))
        self.assertEqual(ident["path"], os.path.realpath(str(self.alive_tv)))
        self.assertEqual(ident["st_size"], self.alive_tv.stat().st_size)
        self.assertEqual(ident["st_mtime_ns"],
                         self.alive_tv.stat().st_mtime_ns)
        missing = str(self.root / "does-not-exist")
        self.assertEqual(verify_alive2._alive_tv_identity(missing),
                         {"path": missing})

    def test_moduleid_temp_path_is_ignored_by_pair_cache_key(self):
        body = (
            "source_filename = \"lifted.c\"\n"
            "target datalayout = \"e-m:e-p:64:64\"\n"
            "target triple = \"x86_64-unknown-linux-gnu\"\n"
            "define i32 @f(i32 %x) #0 !dbg !4 {\n"
            "entry:\n"
            "  %r = add i32 %x, 1\n"
            "  ret i32 %r\n"
            "}\n"
            "attributes #0 = { noinline nounwind }\n"
            "!4 = !{i32 1, !\"f.c\", i32 1, i32 1}\n"
        )
        ir_a = (b"; ModuleID = '/tmp/tmpAAA_lift.ll'\n" + body.encode())
        ir_b = (b"; ModuleID = '/tmp/tmpBBB_lift.ll'\n" + body.encode())
        gt = b"; ModuleID = '/tmp/tmpGT_gt.ll'\n" + body.encode()

        self.assertEqual(
            verify_alive2._normalize_ir_for_cache(ir_a), body.encode())
        self.assertEqual(
            verify_alive2._normalize_ir_for_cache(ir_b), body.encode())
        self.assertEqual(
            verify_alive2._normalize_ir_for_cache(gt), body.encode())

        cfg = {
            "smt_to_ms": 15000,
            "wall_timeout_sec": 30,
            "unroll": 2,
            "cascade_tgt_asm": True,
        }
        alive_tv_id = verify_alive2._alive_tv_identity(str(self.alive_tv))
        key_a = verify_alive2.pair_cache_key(
            "f", gt, ir_a, cfg, alive_tv_id)
        key_b = verify_alive2.pair_cache_key(
            "f", gt, ir_b, cfg, alive_tv_id)
        self.assertEqual(key_a, key_b)

        gt_path = self.root / "moduleid_gt.ll"
        lifted_a = self.root / "tmpAAA_lift.ll"
        lifted_b = self.root / "tmpBBB_lift.ll"
        gt_path.write_bytes(gt)
        lifted_a.write_bytes(ir_a)
        lifted_b.write_bytes(ir_b)
        calls = []

        def fake_run_stage(*args, **kw):
            calls.append(1)
            return _stage(seconds=0.75)

        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=fake_run_stage):
            first = self._run([self._record(
                "FUN_1", "f", "1000",
                gt_path=gt_path, lifted_path=lifted_a)])
            self.assertFalse(first[0]["cached"])
            self.assertEqual(len(calls), 1)

            second = self._run([self._record(
                "FUN_2", "f", "2000",
                gt_path=gt_path, lifted_path=lifted_b)])
            self.assertEqual(len(calls), 1,
                             "ModuleID-only change must hit alive2_cache")
            self.assertTrue(second[0]["cached"])
            self.assertEqual(second[0]["status"], "EQ")

    def test_semantic_ir_changes_still_invalidate_pair_cache_key(self):
        base = (
            b"; ModuleID = '/tmp/tmpAAA_lift.ll'\n"
            b"source_filename = \"lifted.c\"\n"
            b"define i32 @f(i32 %x) #0 !dbg !4 {\n"
            b"entry:\n"
            b"  %r = add i32 %x, 1\n"
            b"  ret i32 %r\n"
            b"}\n"
            b"attributes #0 = { noinline nounwind }\n"
            b"!4 = !{i32 1, !\"f.c\", i32 1, i32 1}\n"
        )
        variants = {
            "instruction": base.replace(
                b"add i32 %x, 1", b"sub i32 %x, 1"),
            "attribute": base.replace(
                b"noinline nounwind", b"noinline nounwind uwtable"),
            "metadata": base.replace(
                b"i32 1, i32 1}\n", b"i32 1, i32 2}\n"),
        }
        cfg = {
            "smt_to_ms": 15000,
            "wall_timeout_sec": 30,
            "unroll": 2,
            "cascade_tgt_asm": True,
        }
        alive_tv_id = verify_alive2._alive_tv_identity(str(self.alive_tv))
        base_key = verify_alive2.pair_cache_key(
            "f", base, base, cfg, alive_tv_id)
        for label, changed in variants.items():
            with self.subTest(variant=label):
                self.assertNotEqual(changed, base)
                self.assertNotEqual(
                    verify_alive2.pair_cache_key(
                        "f", base, changed, cfg, alive_tv_id),
                    base_key,
                    f"{label} change must change pair_cache_key")
                self.assertNotEqual(
                    verify_alive2.pair_cache_key(
                        "f", changed, base, cfg, alive_tv_id),
                    base_key,
                    f"{label} change in gt must change pair_cache_key")

        gt_path = self.root / "sem_gt.ll"
        lifted_path = self.root / "sem_lifted.ll"
        gt_path.write_bytes(base)
        lifted_path.write_bytes(base)
        changed_path = self.root / "sem_lifted_changed.ll"
        changed_path.write_bytes(variants["instruction"])
        calls = []

        def fake_run_stage(*args, **kw):
            calls.append(1)
            return _stage(seconds=0.5)

        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=fake_run_stage):
            first = self._run([self._record(
                "FUN_1", "f", "1000",
                gt_path=gt_path, lifted_path=lifted_path)])
            self.assertFalse(first[0]["cached"])
            second = self._run([self._record(
                "FUN_2", "f", "1000",
                gt_path=gt_path, lifted_path=changed_path)])
            self.assertEqual(len(calls), 2,
                             "semantic IR change must not hit cache")
            self.assertFalse(second[0]["cached"])

    def test_moduleid_text_in_multiline_string_is_not_stripped(self):
        prefix = b"; ModuleID = '/tmp/tmpXXX_lift.ll'\n"
        body_a = (
            b"source_filename = \"lifted.c\"\n"
            b"@s = private constant [24 x i8] c\"line1\\0A\n"
            b"; ModuleID = AAAA\n"
            b"line3\\00\"\n"
            b"define i32 @f(i32 %x) {\n"
            b"entry:\n"
            b"  %r = add i32 %x, 1\n"
            b"  ret i32 %r\n"
            b"}\n"
        )
        body_b = body_a.replace(
            b"; ModuleID = AAAA", b"; ModuleID = BBBB")
        ir_a = prefix + body_a
        ir_b = prefix + body_b
        self.assertEqual(verify_alive2._normalize_ir_for_cache(ir_a),
                         body_a)
        self.assertEqual(verify_alive2._normalize_ir_for_cache(ir_b),
                         body_b)

        cfg = {
            "smt_to_ms": 15000,
            "wall_timeout_sec": 30,
            "unroll": 2,
            "cascade_tgt_asm": True,
        }
        alive_tv_id = verify_alive2._alive_tv_identity(str(self.alive_tv))
        key_a = verify_alive2.pair_cache_key(
            "f", ir_a, ir_a, cfg, alive_tv_id)
        key_b = verify_alive2.pair_cache_key(
            "f", ir_a, ir_b, cfg, alive_tv_id)
        self.assertNotEqual(key_a, key_b,
                            "in-body ModuleID text must affect cache key")

        gt_path = self.root / "multiline_gt.ll"
        lifted_a = self.root / "multiline_lifted_a.ll"
        lifted_b = self.root / "multiline_lifted_b.ll"
        gt_path.write_bytes(ir_a)
        lifted_a.write_bytes(ir_a)
        lifted_b.write_bytes(ir_b)
        calls = []

        def fake_run_stage(*args, **kw):
            calls.append(1)
            return _stage(seconds=0.5)

        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=fake_run_stage):
            first = self._run([self._record(
                "FUN_1", "f", "1000",
                gt_path=gt_path, lifted_path=lifted_a)])
            self.assertFalse(first[0]["cached"])
            self.assertEqual(len(calls), 1)
            second = self._run([self._record(
                "FUN_2", "f", "2000",
                gt_path=gt_path, lifted_path=lifted_b)])
            self.assertEqual(len(calls), 2,
                             "in-body ModuleID change must not hit cache")
            self.assertFalse(second[0]["cached"])

    def test_load_pair_cache_rejects_old_schema_version(self):
        with mock.patch.object(verify_alive2, "run_stage",
                               side_effect=lambda *a, **kw: _stage()):
            first = self._run([self._record("FUN_1", "f", "1000")])
        self.assertFalse(first[0]["cached"])
        json_files = list(self.cache_dir.rglob("*.json"))
        self.assertEqual(len(json_files), 1)
        path = json_files[0]
        doc = json.loads(path.read_text())
        key = doc["cache_key"]
        rec = self._record("FUN_2", "f", "2000")
        self.assertIsNotNone(
            verify_alive2._load_pair_cache(str(self.cache_dir), key, rec))

        for bad in (1, 0, None, "2", 3):
            with self.subTest(schema_version=bad):
                stale = dict(doc)
                if bad is None:
                    stale.pop("schema_version", None)
                else:
                    stale["schema_version"] = bad
                path.write_text(json.dumps(stale))
                self.assertIsNone(
                    verify_alive2._load_pair_cache(
                        str(self.cache_dir), key, rec))


class NativeCliTimeoutTest(unittest.TestCase):
    def _args(self, *extra):
        nsv = _nsv()
        parser = nsv.build_parser()
        return parser.parse_args([
            "--lifted", "x.ll",
            "--debug-elf", "x.debug",
            "--gt-bc", "x.gt.bc",
            "--out-dir", "out",
            *extra,
        ])

    def _cfg(self, *extra):
        nsv = _nsv()
        cfg = dict(nsv.BUILTIN_DEFAULTS)
        return nsv.apply_cli_overrides(cfg, self._args(*extra))

    def test_default_profile_is_15000_30(self):
        cfg = self._cfg()
        self.assertEqual(cfg["smt_to_ms"], 15000)
        self.assertEqual(cfg["wall_timeout_sec"], 30)
        self.assertIsNone(cfg["alive2_cache_dir"])

    def test_fast_timeout_is_7500_15(self):
        cfg = self._cfg("--fast-timeout")
        self.assertEqual(cfg["smt_to_ms"], 7500)
        self.assertEqual(cfg["wall_timeout_sec"], 15)

    def test_explicit_timeouts_override_fast_timeout(self):
        cfg = self._cfg("--fast-timeout", "--smt-to", "12345")
        self.assertEqual(cfg["smt_to_ms"], 12345)
        self.assertEqual(cfg["wall_timeout_sec"], 15)
        cfg = self._cfg("--fast-timeout", "--wall-timeout", "42")
        self.assertEqual(cfg["smt_to_ms"], 7500)
        self.assertEqual(cfg["wall_timeout_sec"], 42)
        cfg = self._cfg("--fast-timeout", "--smt-to", "12345",
                        "--wall-timeout", "42")
        self.assertEqual(cfg["smt_to_ms"], 12345)
        self.assertEqual(cfg["wall_timeout_sec"], 42)

    def test_cache_dir_cli_and_env(self):
        nsv = _nsv()
        cfg = self._cfg("--alive2-cache-dir", "/tmp/alive2-cache")
        self.assertEqual(cfg["alive2_cache_dir"], "/tmp/alive2-cache")
        with mock.patch.dict(
                os.environ,
                {"SEM_EQUIV_ALIVE2_CACHE_DIR": "/tmp/env-cache"}):
            env_cfg = nsv.load_config(None)
        self.assertEqual(env_cfg["alive2_cache_dir"], "/tmp/env-cache")

    def test_empty_cache_dir_cli_clears_env(self):
        nsv = _nsv()
        with mock.patch.dict(
                os.environ,
                {"SEM_EQUIV_ALIVE2_CACHE_DIR": "/tmp/env-cache"}):
            cfg = nsv.load_config(None)
            self.assertEqual(cfg["alive2_cache_dir"], "/tmp/env-cache")
            parser = nsv.build_parser()
            args = parser.parse_args([
                "--lifted", "x.ll",
                "--debug-elf", "x.debug",
                "--gt-bc", "x.gt.bc",
                "--out-dir", "out",
                "--alive2-cache-dir", "",
            ])
            cfg = nsv.apply_cli_overrides(cfg, args)
        self.assertIsNone(cfg["alive2_cache_dir"])


_RUNNER_MODULE = None


def _coreutils_runner():
    global _RUNNER_MODULE
    if _RUNNER_MODULE is None:
        path = Path(
            "/sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py")
        spec = importlib.util.spec_from_file_location(
            "run_coreutils_bench_under_test", str(path))
        mod = importlib.util.module_from_spec(spec)
        sys.modules[spec.name] = mod
        spec.loader.exec_module(mod)
        _RUNNER_MODULE = mod
    return _RUNNER_MODULE


class CoreutilsRunnerSemEquivTest(unittest.TestCase):
    def _run_stage_fields(self, extra_args, *, sem_cache_dir="default"):
        mod = _coreutils_runner()
        parser = mod.build_parser()
        args = parser.parse_args([
            "--sem-equiv",
            *extra_args,
        ])
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            bench_root = root / "bench"
            case_dir = root / "case"
            case_dir.mkdir()
            out_ll = case_dir / "out.ll"
            out_ll.write_text("define i32 @f() { ret i32 0 }\n")
            binary = case_dir / "binary"
            binary.write_bytes(b"\x7fELF")
            debug_path = (
                bench_root / "debug-info" / "coreutils" / "gcc13" / "O2"
                / "prog.debug"
            )
            debug_path.parent.mkdir(parents=True)
            debug_path.write_bytes(b"\x7fELF")
            gt_manifest = (
                bench_root / "gt-ir" / "coreutils" / "gcc13" / "O2" / "prog"
                / "gt_manifest.json"
            )
            gt_manifest.parent.mkdir(parents=True)
            gt_manifest.write_text("{}")
            tool = root / "native-sem-equiv-verify.py"
            tool.write_text("#!/bin/sh\n")
            args.sem_equiv_tool = tool
            args.sem_equiv_workers = 1
            args.timeout = 1.0
            observed = []

            def fake_run_process(command, **kwargs):
                observed.append(list(command))
                return mod.ProcResult(
                    command=command, returncode=0, timed_out=False,
                    wall_sec=0.0, stdout="", stderr="", max_rss_kb=None)

            cache_arg = (
                None if sem_cache_dir == "default"
                else (None if sem_cache_dir is None else sem_cache_dir)
            )
            with mock.patch.object(mod, "run_process",
                                   side_effect=fake_run_process):
                fields = mod.run_sem_equiv_stage(
                    bench_root=bench_root,
                    compiler="gcc13",
                    opt="O2",
                    name="prog",
                    case_dir=case_dir,
                    out_ll=out_ll,
                    binary=binary,
                    args=args,
                    sem_cache_dir=cache_arg,
                )
            self.assertEqual(len(observed), 1)
            return fields["sem_command"]

    def test_explicit_smt_to_survives_fast_timeout(self):
        mod = _coreutils_runner()
        args = mod.build_parser().parse_args([
            "--sem-equiv-fast-timeout",
            "--sem-equiv-smt-to", "15000",
        ])
        self.assertEqual(args.sem_equiv_smt_to, 15000)
        command = self._run_stage_fields([
            "--sem-equiv-fast-timeout",
            "--sem-equiv-smt-to", "15000",
        ])
        self.assertIn("--fast-timeout", command)
        idx = command.index("--smt-to")
        self.assertEqual(command[idx + 1], "15000")

    def test_fast_timeout_omits_smt_to_when_unset(self):
        command = self._run_stage_fields(["--sem-equiv-fast-timeout"])
        self.assertNotIn("--smt-to", command)

    def test_fast_timeout_defaults_to_15000_when_not_fast(self):
        command = self._run_stage_fields([])
        idx = command.index("--smt-to")
        self.assertEqual(command[idx + 1], "15000")

    def test_disabled_cache_clears_cache_dir_arg(self):
        command = self._run_stage_fields([], sem_cache_dir=None)
        idx = command.index("--alive2-cache-dir")
        self.assertEqual(command[idx + 1], "")


class ReportCacheHitsTest(unittest.TestCase):
    def test_build_report_counts_cached_results(self):
        metas = [
            {"pair_dir_name": "p1", "gt_name": "f1", "lifted_name": "lf1",
             "addr": "1000", "status": "READY"},
            {"pair_dir_name": "p2", "gt_name": "f2", "lifted_name": "lf2",
             "addr": "2000", "status": "READY"},
            {"pair_dir_name": "p3", "gt_name": "f3", "lifted_name": "lf3",
             "addr": "3000", "status": "SKIP_COMPLEX_ABI"},
        ]
        alive_results = [
            {"id": "p1", "status": "EQ", "category": "proved_correct",
             "cached": True, "seconds": 0.0, "seconds_stage1": 0.0,
             "stage1": {"status": "EQ"}},
            {"id": "p2", "status": "NEQ", "category": "value_mismatch",
             "cached": False, "seconds": 1.0, "seconds_stage1": 1.0,
             "stage1": {"status": "NEQ"}},
        ]
        doc = report.build_report(
            {}, {}, {"matched": 3}, metas, alive_results,
            wall_seconds_total=1.5)
        self.assertEqual(doc["summary"]["cache_hits"], 1)
        self.assertEqual(doc["summary"]["eq"], 1)
        self.assertEqual(doc["summary"]["neq"], 1)
        self.assertEqual(doc["summary"]["skip_complex_abi"], 1)
        md = report.render_markdown(doc)
        self.assertIn("cache_hits", md)
        self.assertIn("| cache_hits | 1 |", md)

    def test_build_report_cache_hits_zero_when_absent(self):
        doc = report.build_report(
            {}, {}, {"matched": 0}, [], [], wall_seconds_total=0.0)
        self.assertEqual(doc["summary"]["cache_hits"], 0)
        self.assertIn("cache_hits: 0", report.render_markdown(doc))


if __name__ == "__main__":
    unittest.main()
