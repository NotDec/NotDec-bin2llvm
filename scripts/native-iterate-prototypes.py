#!/usr/bin/env python3
"""外部原型迭代驱动：lift 一次（存 bitcode 快照），之后只改原型 JSON 重跑 RE+下游。

原理：external_prototypes 只在 register-elimination 里被消费；它之前的 lift +
stage0 instcombine 与原型无关。于是把 stage0 之后的模块存成 .bc 快照，
后续迭代用 --start-stage register-elimination 从快照起跑。

用法：
  native-iterate-prototypes.py --elf hexx64.so --workdir /tmp/hexx-iter \
      [--gtirb hexx64.gtirb] [--refresh] [--prototypes a.json b.json ...]

每个原型文件跑一次，输出一行指标（unknown/寄存器读/占位/指令数/耗时）并追加到
<workdir>/history.json。--refresh 强制重建快照（换二进制/换解码参数时用）。
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import time
from pathlib import Path

SOURCE_DIR = Path(__file__).resolve().parents[1]
DEFAULT_BIN = SOURCE_DIR / "build/bin/notdec-native-llvm"

# 快照点：第一个"与原型无关"的 stage 之后（默认 pipeline 的第 0 个 stage）。
SNAPSHOT_STAGE = "instcombine"
RESUME_STAGE = "register-elimination"


def stamp(elf: Path, gtirb: Path | None, tool: Path, extra: list[str]) -> dict:
    def stat(path: Path) -> dict:
        st = path.stat()
        return {"path": str(path), "size": st.st_size, "mtime": int(st.st_mtime)}

    return {
        "elf": stat(elf),
        "gtirb": stat(gtirb) if gtirb and gtirb.exists() else None,
        "tool": stat(tool),
        "extra": extra,
    }


def run(cmd: list[str], log: Path) -> int:
    started = time.time()
    with log.open("w") as handle:
        proc = subprocess.run(cmd, stdout=handle, stderr=subprocess.STDOUT)
    print(f"  [{time.time() - started:.1f}s] {log.name}", file=sys.stderr)
    return proc.returncode


def parse_metrics(stderr_text: str) -> dict:
    metrics: dict[str, object] = {}
    m = re.search(r"Native register value sources: (.*)", stderr_text)
    if m:
        for key, value in re.findall(r"(\w+)=(\d+)", m.group(1)):
            metrics[key] = int(value)
    m = re.search(r"notdec\.unknown remaining: total=(\d+)(?: \[([^\]]*)\])?",
                  stderr_text)
    if m:
        metrics["unknown_total"] = int(m.group(1))
        if m.group(2):
            for item in m.group(2).split(", "):
                key, _, value = item.partition("=")
                metrics[f"unknown.{key}"] = int(value)
    return metrics


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--elf", required=True, type=Path)
    parser.add_argument("--workdir", required=True, type=Path)
    parser.add_argument("--gtirb", type=Path)
    parser.add_argument("--tool", type=Path, default=DEFAULT_BIN)
    parser.add_argument("--refresh", action="store_true",
                        help="强制重建 stage0 快照")
    parser.add_argument("--prototypes", nargs="*", type=Path, default=[],
                        help="每个文件跑一次迭代；不给则只跑基线")
    parser.add_argument("--extra-arg", action="append", default=[],
                        help="透传给工具的额外参数（可多次）")
    args = parser.parse_args()

    workdir: Path = args.workdir
    workdir.mkdir(parents=True, exist_ok=True)
    snapdir = workdir / "snap"
    state_path = workdir / "state.json"
    history_path = workdir / "history.json"

    selection = ["--all-confirmed"]
    decode = (["--gtirb", str(args.gtirb)] if args.gtirb else [])
    common = selection + decode + list(args.extra_arg)
    current = stamp(args.elf, args.gtirb, args.tool, common)

    state = json.loads(state_path.read_text()) if state_path.exists() else {}
    snapshot = next(iter(sorted(snapdir.glob(f"*-{SNAPSHOT_STAGE}-after.bc"))), None)
    need_refresh = (args.refresh or snapshot is None
                    or state.get("stamp") != current)

    if need_refresh:
        print("rebuilding stage0 snapshot (lift + stage0) ...", file=sys.stderr)
        snapdir.mkdir(parents=True, exist_ok=True)
        for stale in snapdir.glob("*"):
            stale.unlink()
        cmd = ([str(args.tool), str(args.elf)] + common + [
            "--register-ssa-summary", "--dump-stages", str(snapdir),
            "--dump-stage-bitcode", "--metrics-json",
            str(workdir / "baseline.metrics.json"),
            "-o", str(workdir / "baseline.ll")])
        code = run(cmd, workdir / "baseline.log")
        if code != 0:
            print("baseline run failed; see baseline.log", file=sys.stderr)
            return code
        state = {"stamp": current, "snapshot": None, "baseline":
                 parse_metrics((workdir / "baseline.log").read_text())}
        state["stamp"] = current
        alias = workdir / "baseline.stamp"
        alias.write_text(json.dumps(current, indent=1))
        state["snapshot"] = str(next(iter(sorted(
            snapdir.glob(f"*-{SNAPSHOT_STAGE}-after.bc"))), ""))
        state_path.write_text(json.dumps(state, indent=1))
        snapshot = Path(state["snapshot"])
        print(f"snapshot: {snapshot}", file=sys.stderr)
    else:
        snapshot = Path(state["snapshot"])
        print(f"reuse snapshot: {snapshot}", file=sys.stderr)

    if not snapshot or not snapshot.exists():
        print("snapshot missing", file=sys.stderr)
        return 1

    history = json.loads(history_path.read_text()) if history_path.exists() else []

    def iterate(label: str, prototypes: Path | None) -> None:
        out_ll = workdir / f"{label}.ll"
        log = workdir / f"{label}.log"
        cmd = ([str(args.tool), str(snapshot),
                "--start-stage", RESUME_STAGE, "--register-ssa-summary",
                "--metrics-json", str(workdir / f"{label}.metrics.json"),
                "-o", str(out_ll)])
        if prototypes is not None:
            cmd += ["--external-prototypes", str(prototypes)]
        cmd += list(args.extra_arg)
        code = run(cmd, log)
        text = log.read_text()
        metrics = parse_metrics(text)
        # 指令数从 metrics JSON 取（若工具写出了它）
        metrics_json = workdir / f"{label}.metrics.json"
        if metrics_json.exists():
            data = json.loads(metrics_json.read_text())
            metrics["instructions"] = data.get("module", {}).get("instructions")
        entry = {"label": label,
                 "prototypes": str(prototypes) if prototypes else None,
                 "exit": code, **metrics}
        history.append(entry)
        history_path.write_text(json.dumps(history, indent=1))
        print(f"{label:24s} unknown={metrics.get('unknown_total', '?'):>5} "
              f"local={metrics.get('local_register_reads', '?'):>5} "
              f"clobber={metrics.get('clobber_placeholders', '?'):>5} "
              f"instr={metrics.get('instructions', '?'):>9}")

    if not args.prototypes:
        iterate("baseline-resume", None)
    for prototypes in args.prototypes:
        iterate(prototypes.stem, prototypes)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
