#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""The SOM-C1 module benchmark (doc 18 §23 H11, D202): `tracemaker build` on the pcb-routing-benchmark archive's input,
judged as the archive's verify.py judges (a fresh copy of input/hardware with only c1.kicad_pcb replaced, KiCad's DRC with
schematic parity, no refill) and measured with the archive's own scorer (bench/som_c1_measure.py).

  python3 bench/som_c1.py --archive PATH [--run-id ID] [--build-args="..."] [--deps DIR] [--measure-only BOARD]

--build-args takes its value after "=", as it starts with "--": --build-args="--decap-hold-pct 400".

Writes bench/results/<run-id>/: build/ (the build's folder), judge/drc.json, measure/measure.json, table.md and summary.json
(set, boards, clean_pass, completion, seconds and the scorer's numbers; it shows on the progress site).
"""
from __future__ import annotations

import argparse
import datetime as dt
import json
import pathlib
import shlex
import shutil
import subprocess
import sys
import time

ROOT = pathlib.Path(__file__).resolve().parent.parent
# The recipe of bench/records/som-c1-2026-12 with the M28 features (doc 18 §23): outline 33 x 31 mm on J20 (the module's
# centre), 1.5 mm castellation keep-in, GND on F.Cu, In1.Cu and B.Cu, In1.Cu left to its plane.
RECIPE = ["--outline", "33x31", "--centre", "J20", "--keep-in-mm", "1.5", "--planes", "F.Cu=GND,In1.Cu=GND,B.Cu=GND",
          "--no-tracks-on", "In1.Cu", "--rf-nets", "auto"]
# The winning archive entry by the archive's own scorer, for the table (scoring/RESULTS.md, astra-script-1).
WINNER = {"vias": 160, "track_mm": 733.4, "decap_median_mm": 1.88, "decap_max_mm": 12.78, "rf_total_mm": 10.8}


def judge(archive: pathlib.Path, board: pathlib.Path, out: pathlib.Path) -> dict:
    """verify.py's check: a fresh copy of input/hardware, only c1.kicad_pcb replaced, no refill."""
    hw = out / "hardware"
    if hw.exists():
        shutil.rmtree(hw)
    shutil.copytree(archive / "input/hardware", hw, ignore=shutil.ignore_patterns("models"))
    shutil.copy2(board, hw / "c1/c1.kicad_pcb")
    rep = out / "drc.json"
    subprocess.run(["kicad-cli", "pcb", "drc", "--severity-all", "--schematic-parity", "--format", "json", "-o", str(rep),
                    str(hw / "c1/c1.kicad_pcb")], check=True, stdout=subprocess.DEVNULL, timeout=900)
    d = json.loads(rep.read_text())
    errors = sum(v["severity"] == "error" for v in d["violations"])
    return {"unconnected": len(d["unconnected_items"]), "errors": errors, "parity": len(d["schematic_parity"]),
            "warnings": sum(v["severity"] == "warning" for v in d["violations"]),
            "pass": not d["unconnected_items"] and errors == 0 and not d["schematic_parity"]}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--archive", required=True, help="a clone of github.com/mfiumara/pcb-routing-benchmark")
    ap.add_argument("--run-id", default="som-c1-" + dt.datetime.now().strftime("%Y%m%d-%H%M%S"))
    ap.add_argument("--tracemaker", default=str(ROOT / "build/release/src/app/tracemaker"))
    ap.add_argument("--kicad-python", default=str(ROOT / "scripts/kicad-python"))
    ap.add_argument("--deps", help="folder with shapely for KiCad's Python (see som_c1_measure.py)")
    ap.add_argument("--build-args", default="", help="extra tracemaker build options, given as --build-args='--threads 32'")
    ap.add_argument("--measure-only", help="skip the build: judge and measure this board")
    a = ap.parse_args()
    archive = pathlib.Path(a.archive).resolve()
    out = ROOT / "bench/results" / a.run_id
    out.mkdir(parents=True, exist_ok=True)
    t0 = time.monotonic()
    build = {}
    if a.measure_only:
        board = pathlib.Path(a.measure_only).resolve()
    else:
        src = out / "input"
        if src.exists():
            shutil.rmtree(src)
        shutil.copytree(archive / "input/hardware/c1", src, ignore=shutil.ignore_patterns("models"))
        cmd = [a.tracemaker, "build", str(src / "c1.kicad_pcb"), "-o", str(out / "build"), *RECIPE, *shlex.split(a.build_args)]
        print("$", " ".join(shlex.quote(c) for c in cmd), flush=True)
        rc = subprocess.run(cmd).returncode
        board = out / "build/c1.kicad_pcb"
        bj = out / "build/build.json"
        build = json.loads(bj.read_text()) if bj.exists() else {"exit": rc}
        if not board.exists():
            print("build produced no board", file=sys.stderr)
            (out / "summary.json").write_text(json.dumps({"set": "som-c1", "boards": 1, "clean_pass": 0, "completion": 0.0,
                                                          "seconds": round(time.monotonic() - t0, 1), "error": "build produced no board",
                                                          "build": build.get("steps", build)}, indent=1) + "\n")
            return 2
    seconds = time.monotonic() - t0
    j = judge(archive, board, out / "judge")
    mcmd = [a.kicad_python, str(ROOT / "bench/som_c1_measure.py"), str(archive), str(board), str(out / "measure")]
    if a.deps:
        mcmd += ["--deps", a.deps]
    subprocess.run(mcmd, check=True)
    m = json.loads((out / "measure/measure.json").read_text())
    r, dec, rf = m["routing"], m["decoupling"], m["rf"]["nets"]
    warn = m["drc"].get("warnings_by_type", {})
    metrics = {
        "vias": r["via_count"], "gnd_vias": m["ground_stitching"]["gnd_vias"], "track_mm": round(r["track_length_mm"], 1),
        "decap_median_mm": round(dec["median_mm"], 2), "decap_max_mm": round(dec["max_mm"], 2), "decap_matched": dec["matched_count"],
        "rf_total_mm": round(sum(v["length_mm"] for v in rf.values()), 1), "rf_vias": sum(v["vias"] for v in rf.values()),
        "rf_widths_mm": sorted({w for v in rf.values() for w in v["widths_mm"]}),
        "silk_warnings": sum(n for k, n in warn.items() if k.startswith("silk")),
        "courtyard_overlaps": len(m["placement_checks"]["courtyard_overlaps"]),
    }
    summary = {"set": "som-c1", "boards": 1, "clean_pass": int(j["pass"]), "completion": 1.0 if j["unconnected"] == 0 else 0.0,
               "seconds": round(seconds, 1), "judge": j, "metrics": metrics, "winner": WINNER, "build": build.get("steps", build)}
    (out / "summary.json").write_text(json.dumps(summary, indent=1) + "\n")
    rows = [("KiCad check (unconnected / errors / parity)", f"{j['unconnected']} / {j['errors']} / {j['parity']}", "0 / 0 / 0"),
            ("Vias (GND)", f"{metrics['vias']} ({metrics['gnd_vias']})", WINNER["vias"]),
            ("Track mm", metrics["track_mm"], WINNER["track_mm"]),
            ("Decap median / max mm", f"{metrics['decap_median_mm']} / {metrics['decap_max_mm']}", f"{WINNER['decap_median_mm']} / {WINNER['decap_max_mm']}"),
            ("RF track total mm (vias)", f"{metrics['rf_total_mm']} ({metrics['rf_vias']})", WINNER["rf_total_mm"]),
            ("Silkscreen warnings", metrics["silk_warnings"], 0),
            ("Seconds", summary["seconds"], "")]
    table = "| | TraceMaker | Winner |\n|---|--:|--:|\n" + "".join(f"| {a_} | {b_} | {c_} |\n" for a_, b_, c_ in rows)
    (out / "table.md").write_text(table)
    print(table)
    return 0 if j["pass"] else 2


if __name__ == "__main__":
    sys.exit(main())
