#!/usr/bin/env python3
"""Verify lifted functions against Clang GT IR with Alive2 (two-stage cascade).

Pipeline per binary: align GT bitcode functions to lifted defines via
the standalone ``.debug`` ELF (.symtab + DWARF), canonicalize each pair
into a single-function module pair, then run the Alive2 cascade
(default mode first, ``--tgt-is-asm`` only on NEQ).  Writes
``<out_dir>/sem_equiv.json`` and ``<out_dir>/sem_equiv.md`` (plus
``alignment.json`` and, unless ``--keep-pairs`` is given, a temporary
``pairs/`` tree that is removed at the end; ``alive2_checkpoint.json``
is kept so ``--resume`` can continue an interrupted run).

Exit code is 0 when the pipeline itself completed (per-function
NEQ/TIMEOUT are data, see the report), 1 with ``--fail-on-neq`` when
any function is NEQ, and 2 on setup/internal errors.
"""

import argparse
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import time
import traceback

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))

from sem_equiv import align, canonicalize, report, verify_alive2  # noqa: E402

SCRIPT_DIR = pathlib.Path(__file__).resolve().parent
DEFAULT_CONFIG_PATH = SCRIPT_DIR / "config" / "sem-equiv-default.json"

BUILTIN_DEFAULTS = {
    "llvm_bin_dir": "/sn640/NotDec/llvm-22.1.0.obj/bin",
    "alive_tv": "/sn640/alive2/build/alive-tv",
    "clang": "/sn640/NotDec/llvm-22.1.0.obj/bin/clang",
    "workers": 8,
    "smt_to_ms": 15000,
    "wall_timeout_sec": 30,
    "unroll": 2,
    "cascade_tgt_asm": True,
    "relax_caller_demanded_ret": True,
    "align_mem_intrinsics": True,
    "project_dead_callee_params": True,
    "alive2_cache_dir": None,
}

# env var -> (config key, kind)
ENV_OVERRIDES = {
    "SEM_EQUIV_LLVM_BIN_DIR": ("llvm_bin_dir", str),
    "SEM_EQUIV_ALIVE_TV": ("alive_tv", str),
    "SEM_EQUIV_CLANG": ("clang", str),
    "SEM_EQUIV_WORKERS": ("workers", int),
    "SEM_EQUIV_SMT_TO_MS": ("smt_to_ms", int),
    "SEM_EQUIV_WALL_TIMEOUT_SEC": ("wall_timeout_sec", int),
    "SEM_EQUIV_UNROLL": ("unroll", int),
    "SEM_EQUIV_CASCADE_TGT_ASM": ("cascade_tgt_asm", bool),
    "SEM_EQUIV_RELAX_CALLER_DEMANDED_RET": ("relax_caller_demanded_ret", bool),
    "SEM_EQUIV_ALIGN_MEM_INTRINSICS": ("align_mem_intrinsics", bool),
    "SEM_EQUIV_PROJECT_DEAD_CALLEE_PARAMS": ("project_dead_callee_params", bool),
    "SEM_EQUIV_ALIVE2_CACHE_DIR": ("alive2_cache_dir", str),
}


def _parse_bool(text):
    return text.strip().lower() in ("1", "true", "yes", "on")


def load_config(config_path):
    """Defaults <- config file <- environment."""
    cfg = dict(BUILTIN_DEFAULTS)
    if config_path:
        with open(config_path) as fh:
            file_cfg = json.load(fh)
        if isinstance(file_cfg, dict):
            cfg.update(file_cfg)
    for env_name, (key, kind) in ENV_OVERRIDES.items():
        raw = os.environ.get(env_name)
        if raw is None or raw == "":
            continue
        if kind is int:
            cfg[key] = int(raw)
        elif kind is bool:
            cfg[key] = _parse_bool(raw)
        else:
            cfg[key] = raw
    return cfg


def apply_cli_overrides(cfg, args):
    if args.workers is not None:
        cfg["workers"] = args.workers
    if args.smt_to is not None:
        cfg["smt_to_ms"] = args.smt_to
    if args.wall_timeout is not None:
        cfg["wall_timeout_sec"] = args.wall_timeout
    if getattr(args, "fast_timeout", False):
        if getattr(args, "smt_to", None) is None:
            cfg["smt_to_ms"] = 7500
        if getattr(args, "wall_timeout", None) is None:
            cfg["wall_timeout_sec"] = 15
    if getattr(args, "alive2_cache_dir", None) is not None:
        cfg["alive2_cache_dir"] = args.alive2_cache_dir or None
    if args.unroll is not None:
        cfg["unroll"] = args.unroll
    if args.no_relax_ret:
        cfg["relax_caller_demanded_ret"] = False
    if args.no_cascade_tgt_asm:
        cfg["cascade_tgt_asm"] = False
    return cfg


def build_parser():
    p = argparse.ArgumentParser(
        prog="native-sem-equiv-verify.py",
        description="Function-level semantic-equivalence verification of a "
                    "lifted binary against Clang GT IR (Alive2 two-stage "
                    "cascade). See scripts/sem_equiv/README.md.",
        epilog="Config precedence: built-in defaults < --config file "
               "(default scripts/config/sem-equiv-default.json) < "
               "SEM_EQUIV_* environment variables < CLI flags. "
               "Env vars: SEM_EQUIV_LLVM_BIN_DIR, SEM_EQUIV_ALIVE_TV, "
               "SEM_EQUIV_CLANG, SEM_EQUIV_WORKERS, SEM_EQUIV_SMT_TO_MS, "
               "SEM_EQUIV_WALL_TIMEOUT_SEC, SEM_EQUIV_UNROLL, "
               "SEM_EQUIV_CASCADE_TGT_ASM, "
               "SEM_EQUIV_RELAX_CALLER_DEMANDED_RET, "
               "SEM_EQUIV_ALIGN_MEM_INTRINSICS, "
               "SEM_EQUIV_PROJECT_DEAD_CALLEE_PARAMS, "
               "SEM_EQUIV_ALIVE2_CACHE_DIR.")
    p.add_argument("--lifted", required=True, help="lifted LLVM IR (.ll)")
    p.add_argument("--debug-elf", required=True,
                   help="standalone .debug ELF (objcopy --only-keep-debug)")
    p.add_argument("--stripped-elf", default=None,
                   help="stripped ELF carrying section payloads "
                        "(recommended; used for .rodata/.data contents)")
    group = p.add_mutually_exclusive_group(required=True)
    group.add_argument("--gt-manifest",
                       help="gt_manifest.json mapping TUs to .gt.bc files")
    group.add_argument("--gt-bc",
                       help="single-TU GT bitcode (.gt.bc from clang_gt_wrap.sh)")
    p.add_argument("--out-dir", required=True, help="output directory")
    p.add_argument("--config", default=None,
                   help="config JSON (default: "
                        "scripts/config/sem-equiv-default.json)")
    p.add_argument("--workers", type=int, default=None,
                   help="parallel workers (default: config, 8)")
    p.add_argument("--smt-to", type=int, default=None, metavar="MS",
                   help="Alive2 --smt-to in ms (default: config, 15000)")
    p.add_argument("--wall-timeout", type=int, default=None, metavar="SEC",
                   help="per-stage wall timeout in seconds "
                        "(default: config, 30)")
    p.add_argument("--fast-timeout", action="store_true",
                   help="non-default fast profile: smt-to 7500ms and "
                        "wall-timeout 15s unless explicitly overridden")
    p.add_argument("--alive2-cache-dir", default=None,
                   help="shared cross-case pair result cache directory")
    p.add_argument("--unroll", type=int, default=None,
                   help="Alive2 src/tgt unroll (default: config, 2)")
    p.add_argument("--no-relax-ret", action="store_true",
                   help="do not relax caller-demanded return widths")
    p.add_argument("--no-cascade-tgt-asm", action="store_true",
                   help="disable the --tgt-is-asm fallback stage")
    p.add_argument("--resume", action="store_true",
                   help="reuse <out-dir>/alive2_checkpoint.json if present")
    p.add_argument("--keep-pairs", action="store_true",
                   help="keep the canonicalized pair modules under "
                        "<out-dir>/pairs/")
    p.add_argument("--fail-on-neq", action="store_true",
                   help="exit 1 if any function verifies NEQ (for CI)")
    return p


def _require_file(parser, path, flag):
    if path is not None and not os.path.isfile(path):
        parser.error(f"{flag} file not found: {path}")


def _gt_ret_targets(alignment):
    """{gt_name: gt_ret_type} parsed from GT bc define lines."""
    targets = {}
    for m in alignment.get("matched", []):
        bc = m.get("gt_bc_path")
        if not bc:
            continue
        defines = align.bc_defines(bc)
        line = defines.get(m["gt_name"])
        if not line:
            continue
        sig = canonicalize.parse_sig_line(line)
        if sig:
            targets[m["gt_name"]] = sig["ret"]
    return targets


_PYELFTTOOLS_UNAVAILABLE = object()


def _parse_readelf_symtab_output(text):
    """Parse only the ``.symtab`` block of ``readelf -sW`` output.

    Returns the set of defined symbol names, or ``None`` when no
    ``Symbol table '.symtab'`` block is present (e.g. a stripped ELF
    with only ``.dynsym``) or a line fails to parse.
    """
    names = set()
    found_symtab = False
    in_symtab = False
    for raw_line in (text or "").splitlines():
        line = raw_line.rstrip("\r\n")
        if line.startswith("Symbol table "):
            if line.startswith("Symbol table '.symtab'"):
                found_symtab = True
                in_symtab = True
            else:
                in_symtab = False
            continue
        if not in_symtab:
            continue
        stripped = line.strip()
        if not stripped:
            continue
        if stripped.startswith("Num:"):
            continue
        if not line[0].isspace():
            # Some other readelf section ended the symbol block.
            in_symtab = False
            continue
        m = re.match(
            r"^\s*\d+:\s+[0-9a-fA-F]+\s+\d+\s+(\S+)\s+(\S+)\s+(\S+)\s+"
            r"(\S+)\s*(.*)$", line)
        if not m:
            return None
        typ, bind, vis, ndx, name_part = m.groups()
        if ndx in ("UND", "UNDEF"):
            continue
        name_part = re.sub(r"\s+\(\d+\)\s*$", "", name_part.strip())
        name = name_part.split("@", 1)[0].strip()
        if not name:
            continue
        if typ in ("FILE", "SECTION"):
            continue
        # FUNC / IFUNC / GNU_IFUNC / OBJECT are extracted; any
        # unknown/other type is included conservatively rather than
        # silently dropped.
        names.add(name)
    if not found_symtab:
        return None
    return names


def _symtab_names_pyelftools(path):
    try:
        from elftools.elf.elffile import ELFFile
    except Exception:
        return _PYELFTTOOLS_UNAVAILABLE
    try:
        with open(path, "rb") as fh:
            elf = ELFFile(fh)
            sec = elf.get_section_by_name(".symtab")
            if sec is None:
                return None
            if getattr(sec.header, "sh_type", None) != "SHT_SYMTAB":
                return None
            if not hasattr(sec, "iter_symbols"):
                return None
            names = set()
            for sym in sec.iter_symbols():
                shndx = sym["st_shndx"]
                if shndx == 0 or shndx == "SHN_UNDEF":
                    continue
                raw_name = sym.name or ""
                name = raw_name.split("@", 1)[0].strip()
                if not name:
                    continue
                try:
                    typ = sym["st_info"]["type"]
                except Exception:
                    return None
                if typ in ("STT_FILE", "STT_SECTION"):
                    continue
                names.add(name)
            return names
    except Exception:
        return None


def _collect_symtab_names(debug_elf):
    result = _symtab_names_pyelftools(debug_elf)
    if result is not _PYELFTTOOLS_UNAVAILABLE:
        return result
    try:
        proc = subprocess.run(["readelf", "-sW", debug_elf],
                              capture_output=True, text=True, timeout=60)
    except Exception:
        return None
    if proc.returncode != 0:
        return None
    return _parse_readelf_symtab_output(proc.stdout or "")


def extract_linked_funcs(debug_elf, alignment=None):
    """Set of function/object symbol names actually linked into the binary.

    Uses the standalone debug ELF's ``.symtab`` only (pyelftools,
    falling back to ``readelf -sW`` with an explicit ``.symtab`` block
    check): every non-``UND`` ``FUNC``/``GNU_IFUNC``/``IFUNC`` and
    ``OBJECT`` symbol (LOCAL static bodies as well as GLOBAL/WEAK,
    plus conservatively any unknown non-metadata type) is kept together
    with its compiler-suffix-normalised base name (``.part.N`` /
    ``.cold[.N]`` / ``.isra.N`` / ``.constprop.N`` / ``.llvm.N`` /
    ``.lto_priv.N`` / ``.localalias[.N]`` / ``.clone.N``).  Data
    objects are included so ``analyze_demanded`` can recognise linked
    data-only TUs whose global tables take target addresses.  All
    ``gt_name`` values from ``alignment["matched"]`` are merged in.
    Returns ``None`` when there is no ``.symtab`` (e.g. stripped ELF
    with only ``.dynsym``), parsing fails, or no symbols are found --
    ``analyze_demanded`` then falls back to the conservative full GT
    bitcode scan.
    """
    if not debug_elf or not os.path.isfile(debug_elf):
        return None
    names = _collect_symtab_names(debug_elf)
    if not names:
        return None
    linked = set()
    for name in names:
        linked.add(name)
        base = canonicalize.strip_compiler_suffix(name)
        if base:
            linked.add(base)
    for matched in (alignment or {}).get("matched", []) or []:
        gt_name = matched.get("gt_name")
        if gt_name:
            linked.add(gt_name)
            base = canonicalize.strip_compiler_suffix(gt_name)
            if base:
                linked.add(base)
    return linked


def main(argv=None):
    parser = build_parser()
    args = parser.parse_args(argv)
    for flag, path in (("--lifted", args.lifted),
                       ("--debug-elf", args.debug_elf),
                       ("--stripped-elf", args.stripped_elf),
                       ("--gt-manifest", args.gt_manifest),
                       ("--gt-bc", args.gt_bc)):
        _require_file(parser, path, flag)
    config_path = args.config
    if config_path is None and DEFAULT_CONFIG_PATH.is_file():
        config_path = str(DEFAULT_CONFIG_PATH)
    if args.config is not None and not os.path.isfile(args.config):
        parser.error(f"--config file not found: {args.config}")
    try:
        cfg = load_config(config_path)
        cfg = apply_cli_overrides(cfg, args)
        cfg["workers"] = int(cfg["workers"])
        cfg["smt_to_ms"] = int(cfg["smt_to_ms"])
        cfg["wall_timeout_sec"] = int(cfg["wall_timeout_sec"])
        cfg["unroll"] = int(cfg["unroll"])
        for key in ("cascade_tgt_asm", "relax_caller_demanded_ret",
                    "align_mem_intrinsics", "project_dead_callee_params"):
            cfg[key] = bool(cfg[key])
    except (ValueError, json.JSONDecodeError) as exc:
        parser.error(f"invalid configuration: {exc}")
    if cfg["workers"] < 1 or cfg["smt_to_ms"] < 1 \
            or cfg["wall_timeout_sec"] < 1 or cfg["unroll"] < 0:
        parser.error("workers/smt-to/wall-timeout must be >= 1, unroll >= 0")
    if not os.path.isfile(cfg["alive_tv"]):
        parser.error(f"alive-tv not found (config alive_tv): {cfg['alive_tv']}")

    t_start = time.time()
    out_dir = pathlib.Path(args.out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    pairs_root = out_dir / "pairs"
    checkpoint_path = out_dir / "alive2_checkpoint.json"

    canonicalize.configure_tools(cfg["llvm_bin_dir"])
    align.configure_tools(os.path.join(cfg["llvm_bin_dir"], "llvm-dis"))

    try:
        # 1. Align ------------------------------------------------------
        alignment = align.align_inputs(
            args.lifted, args.debug_elf,
            gt_manifest_path=args.gt_manifest,
            gt_bc_path=args.gt_bc)
        with open(out_dir / "alignment.json", "w") as fh:
            json.dump(alignment, fh, indent=2)
            fh.write("\n")
        counts = alignment["counts"]
        print(f"alignment: matched={counts['matched']} "
              f"missing_in_lifted={counts['missing_in_lifted']} "
              f"extra_in_lifted={counts['extra_in_lifted']} "
              f"crt_skipped={counts['crt_skipped']}", flush=True)

        # 2. Case data + case-level analyses ----------------------------
        manifest = None
        if args.gt_manifest:
            with open(args.gt_manifest) as fh:
                manifest = json.load(fh)
        case_data = canonicalize.CaseData(
            args.debug_elf, args.stripped_elf, args.lifted, manifest,
            alignment, manifest_path=args.gt_manifest,
            single_gt_bc=args.gt_bc)

        demanded_map = {}
        if cfg["relax_caller_demanded_ret"]:
            if args.gt_manifest:
                demanded_bcs = canonicalize.collect_bc_paths(case_data.manifest)
            else:
                demanded_bcs = [os.path.abspath(args.gt_bc)]
            targets = _gt_ret_targets(alignment)
            exported = canonicalize.exported_dynsyms(
                [args.debug_elf, args.stripped_elf])
            linked_funcs = extract_linked_funcs(args.debug_elf, alignment)
            if linked_funcs is None:
                linked_note = "full-scan fallback"
            else:
                linked_note = f"linked_funcs={len(linked_funcs)}"
            demanded_map = canonicalize.analyze_demanded(
                targets, demanded_bcs, exported_names=exported,
                linked_funcs=linked_funcs, transitive_ret=True)
            print(f"demanded-ret analysis: {len(demanded_map)} targets "
                  f"over {len(demanded_bcs)} bitcode files "
                  f"({linked_note}, transitive_ret=True)", flush=True)

        dead_map = {}
        demanded_param_widths = {}
        if cfg["project_dead_callee_params"]:
            if args.gt_manifest:
                dead_bcs = canonicalize.collect_dead_scan_bc_paths(
                    case_data.manifest)
            else:
                dead_bcs = [os.path.abspath(args.gt_bc)]
            dead_map = canonicalize.build_dead_map(
                dead_bcs, workers=cfg["workers"])
            n_dead = sum(1 for v in dead_map.values() if v)
            print(f"dead-param scan: {len(dead_bcs)} bitcode files, "
                  f"{len(dead_map)} functions, {n_dead} with dead params",
                  flush=True)
            # GT-verified narrowed callee parameters (v2b width
            # projection alongside dead-param projection).  Unlike
            # the dead scan this needs every TU bitcode, not just
            # direct objects/archives (e.g. ``get_type_indicator``
            # lives in a TU file).
            if args.gt_manifest:
                width_bcs = canonicalize.collect_bc_paths(
                    case_data.manifest)
            else:
                width_bcs = [os.path.abspath(args.gt_bc)]
            demanded_param_widths = \
                canonicalize.build_demanded_param_widths(
                    width_bcs, workers=cfg["workers"])
            n_narrowed = sum(len(v) for v in demanded_param_widths.values())
            print(f"demanded-param-width scan: {len(width_bcs)} bitcode "
                  f"files, {len(demanded_param_widths)} functions, "
                  f"{n_narrowed} narrowed params", flush=True)

        # 3. Canonicalize ------------------------------------------------
        if pairs_root.exists():
            shutil.rmtree(pairs_root)
        # Bounded same-module GT callee inlining (v2e): thread every GT
        # bitcode of this binary plus a once-built definition index so
        # canonicalize can resolve a GT-only callee to its unique GT
        # definition (or prove there is none / several conflicting).
        if args.gt_manifest:
            gt_inline_bcs = canonicalize.collect_bc_paths(case_data.manifest)
        else:
            gt_inline_bcs = [os.path.abspath(args.gt_bc)]
        gt_def_index = canonicalize.build_gt_definition_index(
            gt_inline_bcs, workers=cfg["workers"])
        print(f"gt-tail-inline definition index: {len(gt_inline_bcs)} "
              f"bitcode files, {len(gt_def_index)} functions", flush=True)
        pair_metas = canonicalize.canonicalize_case(
            case_data, alignment, str(pairs_root),
            demanded_map=demanded_map, dead_map=dead_map,
            demanded_param_widths=demanded_param_widths,
            relax_ret=bool(cfg["relax_caller_demanded_ret"]),
            align_mem_intrinsics=bool(cfg["align_mem_intrinsics"]),
            project_dead_callee_params=bool(
                cfg["project_dead_callee_params"]),
            gt_bc_paths=gt_inline_bcs, gt_def_index=gt_def_index)
        n_ready = sum(1 for m in pair_metas if m["status"] == "READY")
        n_skip = sum(1 for m in pair_metas
                     if m["status"] == "SKIP_COMPLEX_ABI")
        n_vfail = sum(1 for m in pair_metas if m["status"] == "VERIFY_FAIL")
        print(f"canonicalized: ready={n_ready} skip_complex_abi={n_skip} "
              f"verify_fail={n_vfail}", flush=True)

        # 4. Alive2 cascade ----------------------------------------------
        records = []
        for meta in pair_metas:
            if meta["status"] != "READY":
                continue
            pair_dir = pathlib.Path(meta["pair_dir"])
            records.append({
                "id": meta["pair_dir_name"],
                "gt_name": meta["gt_name"],
                "lifted_name": meta.get("lifted_name"),
                "addr": meta.get("addr"),
                "gt_path": str(pair_dir / "gt_canonical.ll"),
                "lifted_path": str(pair_dir / "lifted_canonical.ll"),
            })
        alive_results = verify_alive2.run_cascade(
            records, cfg["alive_tv"], workers=cfg["workers"],
            smt_to_ms=cfg["smt_to_ms"],
            wall_timeout_sec=cfg["wall_timeout_sec"],
            unroll=cfg["unroll"],
            cascade_tgt_asm=bool(cfg["cascade_tgt_asm"]),
            checkpoint_path=str(checkpoint_path),
            resume=bool(args.resume),
            cache_dir=cfg.get("alive2_cache_dir"))

        # 5. Report --------------------------------------------------------
        inputs = {
            "lifted": os.path.abspath(args.lifted),
            "debug_elf": os.path.abspath(args.debug_elf),
            "stripped_elf": os.path.abspath(args.stripped_elf)
            if args.stripped_elf else None,
            "gt_manifest": os.path.abspath(args.gt_manifest)
            if args.gt_manifest else None,
            "gt_bc": os.path.abspath(args.gt_bc) if args.gt_bc else None,
            "out_dir": os.path.abspath(str(out_dir)),
        }
        doc = report.build_report(
            inputs, cfg, counts, pair_metas, alive_results,
            wall_seconds_total=time.time() - t_start)
        json_path, md_path = report.write_report(out_dir, doc)
        s = doc["summary"]
        print(f"done in {s['wall_seconds_total']:.1f}s: matched={s['matched']} "
              f"ready={s['ready']} EQ={s['eq']} NEQ={s['neq']} "
              f"TIMEOUT={s['timeout']} ERROR={s['error']} "
              f"SKIP_COMPLEX_ABI={s['skip_complex_abi']} "
              f"VERIFY_FAIL={s['VERIFY_FAIL']}", flush=True)
        print(f"wrote {json_path} and {md_path}", flush=True)

        # 6. Cleanup -----------------------------------------------------
        if not args.keep_pairs and pairs_root.exists():
            shutil.rmtree(pairs_root)
    except SystemExit:
        raise
    except Exception:
        traceback.print_exc()
        print("native-sem-equiv-verify: internal error "
              "(rerun with --resume to continue from the checkpoint)",
              file=sys.stderr)
        return 2

    if args.fail_on_neq and doc["summary"]["neq"] > 0:
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
