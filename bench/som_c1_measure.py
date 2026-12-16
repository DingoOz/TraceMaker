#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Measure one SOM-C1 board with the pcb-routing-benchmark archive's own scorer (doc 18 §23 H11).

Run with KiCad's Python (scripts/kicad-python). Imports the archive's scoring/score.py and calls its measure() on the
same file layout its setup_work() builds (the input schematics and project, absolute library tables), with its DRC
command. The archive is not modified.

  som_c1_measure.py ARCHIVE BOARD.kicad_pcb OUTDIR [--deps DIR]

--deps: a folder with shapely for KiCad's Python (pip install --target DIR shapely), if KiCad's Python lacks it.
Writes OUTDIR/measure.json (the scorer's record) and OUTDIR/drc.json.
"""
import argparse
import json
import pathlib
import shutil
import subprocess
import sys

ap = argparse.ArgumentParser()
ap.add_argument("archive")
ap.add_argument("board")
ap.add_argument("out")
ap.add_argument("--deps")
a = ap.parse_args()
archive, board_in, out = (pathlib.Path(p).resolve() for p in (a.archive, a.board, a.out))
if a.deps:
    sys.path.insert(0, str(pathlib.Path(a.deps).resolve()))
sys.path.insert(0, str(archive / "scoring"))
import score  # noqa: E402  (imports pcbnew, wx, shapely; defines functions only)
import pcbnew as pcb  # noqa: E402

work = out / "work"
if work.exists():
    shutil.rmtree(work)
work.mkdir(parents=True)
for src in score.INPUT.glob("*.kicad_sch"):
    shutil.copy2(src, work / src.name)
shutil.copy2(board_in, work / "c1.kicad_pcb")
shutil.copy2(score.INPUT / "c1.kicad_pro", work / "c1.kicad_pro")
(work / "fp-lib-table").write_text('(fp_lib_table (version 7) (lib (name "fiumaralabs")(type "KiCad")(uri "' + str(score.LIB) + '")(options "")(descr "")))\n')
(work / "sym-lib-table").write_text('(sym_lib_table (version 7) (lib (name "fiumaralabs")(type "KiCad")(uri "' +
                                    str(score.R / "input/hardware/lib/symbols/fiumaralabs.kicad_sym") + '")(options "")(descr "")))\n')
cmd = ["kicad-cli", "pcb", "drc", "--severity-all", "--schematic-parity", "--format", "json", "-o", str(out / "drc.json"), str(work / "c1.kicad_pcb")]
subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
# No wx.App: measure() needs none, and a container has no display.
base_board = pcb.LoadBoard(str(score.INPUT / "c1.kicad_pcb"))
base = {f.GetReference(): f for f in base_board.GetFootprints()}
_, pins, rf_paths = score.netlist()
res = score.measure(work / "c1.kicad_pcb", "tracemaker", {"board_exists": True}, base, pins, rf_paths)
res["drc"] = score.drc_summary(out / "drc.json", {"command": " ".join(cmd[:-1])})
(out / "measure.json").write_text(json.dumps(res, indent=1, default=str))
