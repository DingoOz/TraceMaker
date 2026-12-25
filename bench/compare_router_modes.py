#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compare TraceMaker router modes (astar vs global variants) on one or more KiCad PCBs (issue #100).

Runs each board with `--router-mode=<mode>` and prints a Markdown table comparing completion rate,
via count, track length, DRC violations (when --drc is enabled), global planner overflow, and wall-clock time.

Usage:
  python3 bench/compare_router_modes.py board1.kicad_pcb [board2.kicad_pcb ...]
  python3 bench/compare_router_modes.py --modes astar,global,global-congestion --work 3000000 --drc board.kicad_pcb
"""

from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
from pathlib import Path


def run_drc(tm: Path, pcb: Path, out_json: Path) -> int | None:
    proc = subprocess.run(
        [str(tm), "drc", str(pcb), "--json", str(out_json)],
        capture_output=True,
        text=True,
    )
    if not out_json.exists():
        return None
    try:
        data = json.loads(out_json.read_text())
    except json.JSONDecodeError:
        return None
    if isinstance(data, dict):
        if "errors" in data and isinstance(data["errors"], int):
            return data["errors"]
        if "violations" in data and isinstance(data["violations"], list):
            return len(data["violations"])
        if "counts" in data and isinstance(data["counts"], dict):
            return sum(int(v) for v in data["counts"].values() if isinstance(v, (int, float)))
    return 0 if proc.returncode == 0 else None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("boards", nargs="+", type=Path, help="Input .kicad_pcb files")
    ap.add_argument(
        "--tracemaker",
        type=Path,
        default=Path("build/release/src/app/tracemaker"),
        help="Path to tracemaker binary (default: build/release/src/app/tracemaker)",
    )
    ap.add_argument(
        "--modes",
        default="astar,global,global-confine,global-congestion",
        help="Comma-separated list of --router-mode values",
    )
    ap.add_argument("--work", type=int, default=3_000_000, help="Work budget per run (default: 3000000)")
    ap.add_argument("--out", type=Path, default=Path("build/router-modes"), help="Output directory")
    ap.add_argument("--drc", action="store_true", help="Run `tracemaker drc` on each routed output")
    args = ap.parse_args()

    if not args.tracemaker.exists():
        print(f"error: tracemaker binary not found: {args.tracemaker}", file=sys.stderr)
        return 1

    modes = [m.strip() for m in args.modes.split(",") if m.strip()]
    args.out.mkdir(parents=True, exist_ok=True)
    rows: list[dict] = []

    for board in args.boards:
        if not board.exists():
            print(f"error: board not found: {board}", file=sys.stderr)
            return 1
        stem = board.parent.name if board.name == "unrouted.kicad_pcb" else board.stem
        for mode in modes:
            run_dir = args.out / stem
            run_dir.mkdir(parents=True, exist_ok=True)
            out_pcb = run_dir / f"{mode}.kicad_pcb"
            out_json = run_dir / f"{mode}.json"
            cmd = [
                str(args.tracemaker),
                "route",
                str(board),
                "-o",
                str(out_pcb),
                "--router-mode",
                mode,
                "--work",
                str(args.work),
                "--variants",
                "1",
                "--threads",
                "1",
                "--no-kb",
                "--no-gpu",
                "--json",
                str(out_json),
            ]
            t0 = time.monotonic()
            proc = subprocess.run(cmd, capture_output=True, text=True)
            wall_s = time.monotonic() - t0
            if not out_json.exists():
                print(f"error: {board} [{mode}] failed (rc={proc.returncode}):\n{proc.stderr}", file=sys.stderr)
                return 1
            summary = json.loads(out_json.read_text())
            style = summary.get("style", {}) if isinstance(summary.get("style"), dict) else {}
            gp = summary.get("global_plan", {}) if isinstance(summary.get("global_plan"), dict) else {}
            drc_count = run_drc(args.tracemaker, out_pcb, run_dir / f"{mode}.drc.json") if args.drc else None
            rows.append(
                {
                    "board": stem,
                    "mode": mode,
                    "routed": summary.get("routed", 0),
                    "connections": summary.get("connections", 0),
                    "completion_pct": summary.get("completion_pct", 0.0),
                    "vias": summary.get("vias", 0),
                    "tracks": summary.get("tracks", 0),
                    "length_mm": style.get("length_mm"),
                    "drc": drc_count,
                    "overflow_edges": gp.get("overflow_edges"),
                    "seconds": round(summary.get("seconds", wall_s), 3),
                    "wall_s": round(wall_s, 3),
                }
            )

    summary_path = args.out / "summary.json"
    summary_path.write_text(json.dumps(rows, indent=2) + "\n")

    print("| board | mode | routed | comp % | vias | tracks | length (mm) | drc | overflow | time (s) |")
    print("|---|---|---|---|---|---|---|---|---|---|")
    for r in rows:
        length = f"{r['length_mm']:.1f}" if isinstance(r["length_mm"], (int, float)) else "-"
        drc = str(r["drc"]) if r["drc"] is not None else "-"
        ovf = str(r["overflow_edges"]) if r["overflow_edges"] is not None else "-"
        print(
            f"| {r['board']} | {r['mode']} | {r['routed']}/{r['connections']} | {r['completion_pct']:.2f} "
            f"| {r['vias']} | {r['tracks']} | {length} | {drc} | {ovf} | {r['seconds']:.2f} |"
        )
    print(f"\nWrote {summary_path}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
