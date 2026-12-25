#!/usr/bin/env python3
"""Judge a board the way verify.py does: a fresh copy of input/hardware with only c1.kicad_pcb replaced,
kicad-cli pcb drc --severity-all --schematic-parity (optionally after --refill-zones --save-board).

  judge.py BOARD.kicad_pcb OUTDIR [--refill] [--png]

--refill: refill zones and keep the refilled board as OUTDIR/c1.kicad_pcb (the submission), then judge it
          again without refilling, like the benchmark's baseline.
Writes OUTDIR/drc.json, OUTDIR/judge.json and optionally OUTDIR/combined.png.
"""
import argparse
import collections
import json
import pathlib
import shutil
import subprocess
import tempfile

ROOT = pathlib.Path(__file__).resolve().parents[3]
EXP = pathlib.Path(__file__).resolve().parents[1]
LAYERS = "F.Cu,In1.Cu,In2.Cu,In3.Cu,In4.Cu,B.Cu,F.Silkscreen,Edge.Cuts,F.Fab"


def drc(board, report, refill=False):
    cmd = ["kicad-cli", "pcb", "drc", "--severity-all", "--schematic-parity", "--format", "json", "-o", str(report)]
    if refill:
        cmd += ["--refill-zones", "--save-board"]
    subprocess.run(cmd + [str(board)], check=True, stdout=subprocess.DEVNULL, timeout=600)
    d = json.loads(report.read_text())
    errs = [v for v in d["violations"] if v["severity"] == "error"]
    return {
        "unconnected": len(d["unconnected_items"]),
        "errors": len(errs),
        "warnings": sum(v["severity"] == "warning" for v in d["violations"]),
        "parity": len(d["schematic_parity"]),
        "error_types": dict(collections.Counter(v["type"] for v in errs)),
        "warning_types": dict(collections.Counter(v["type"] for v in d["violations"] if v["severity"] == "warning")),
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("board")
    ap.add_argument("outdir")
    ap.add_argument("--refill", action="store_true")
    ap.add_argument("--png", action="store_true")
    a = ap.parse_args()
    out = pathlib.Path(a.outdir).resolve()
    out.mkdir(parents=True, exist_ok=True)
    (EXP / "tmp").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="judge-", dir=EXP / "tmp") as tmp:
        hw = pathlib.Path(tmp) / "hardware"
        shutil.copytree(ROOT / "input/hardware", hw)
        board = hw / "c1/c1.kicad_pcb"
        shutil.copyfile(a.board, board)
        res = {}
        if a.refill:
            res["refill_pass"] = drc(board, out / "drc-refill.json", refill=True)
        shutil.copyfile(board, out / "c1.kicad_pcb")
        res.update(drc(board, out / "drc.json"))
        res["pass"] = res["unconnected"] == 0 and res["errors"] == 0 and res["parity"] == 0
        if a.png:
            svg = pathlib.Path(tmp) / "c.svg"
            subprocess.run(["kicad-cli", "pcb", "export", "svg", "--layers", LAYERS, "--mode-single", "--fit-page-to-board",
                            "--exclude-drawing-sheet", "-o", str(svg), str(board)], check=True, stdout=subprocess.DEVNULL)
            subprocess.run(["cairosvg", str(svg), "-o", str(out / "combined.png"), "--output-width", "1600", "-b", "white"], check=False)
    (out / "judge.json").write_text(json.dumps(res, indent=1))
    print(json.dumps(res, indent=1))


if __name__ == "__main__":
    main()
