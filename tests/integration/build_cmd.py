#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""`tracemaker build` takes a board with parked parts to a placed, routed board in one command (doc 18 §23 H9, D202).

  build_cmd.py <tracemaker> <work dir>

A connector J1 (the board's centre, unlocked in the input) and three resistors parked beside the board, no outline. The build
adds a 20 x 14 mm outline centred on J1 and locks J1, adds a GND plane on B.Cu and a 1 mm keep-in, places and routes, runs the
silkscreen pass and skips KiCad's DRC (--no-drc). Checks: exit 0, build.json lists the five steps with exit 0 (drc skipped), the
result has the outline, the plane and the keep-in, J1 is locked where it was, every resistor lies inside the keep-in, the
engine's own DRC finds nothing unconnected, and a second run gives the same board byte for byte.
"""
import json
import pathlib
import re
import shutil
import subprocess
import sys

BOARD = """(kicad_pcb (version 20240108) (generator "pcbnew")
  (general (thickness 1.6))
  (layers (0 "F.Cu" signal) (31 "B.Cu" signal) (37 "F.SilkS" user) (39 "F.Mask" user) (44 "Edge.Cuts" user) (49 "F.CrtYd" user))
  (setup (pad_to_mask_clearance 0))
  (net 0 "") (net 1 "A") (net 2 "B") (net 3 "GND")
  (footprint "J" (layer "F.Cu") (at 50 50)
    (property "Reference" "J1" (at 0 -2.5 0) (layer "F.SilkS") (effects (font (size 0.8 0.8) (thickness 0.12))))
    (fp_rect (start -2.5 -1.5) (end 2.5 1.5) (stroke (width 0.05) (type solid)) (fill none) (layer "F.CrtYd"))
    (pad "1" smd rect (at -1.5 0) (size 1 2) (layers "F.Cu" "F.Mask") (net 1 "A"))
    (pad "2" smd rect (at 0 0) (size 1 2) (layers "F.Cu" "F.Mask") (net 2 "B"))
    (pad "3" smd rect (at 1.5 0) (size 1 2) (layers "F.Cu" "F.Mask") (net 3 "GND")))
"""
for i, (x, a, b) in enumerate([(80, "A", "B"), (85, "B", "GND"), (90, "A", "GND")]):
    nets = {"A": 1, "B": 2, "GND": 3}
    BOARD += f"""  (footprint "R" (layer "F.Cu") (at {x} 80)
    (property "Reference" "R{i + 1}" (at 0 -1.5 0) (layer "F.SilkS") (effects (font (size 0.8 0.8) (thickness 0.12))))
    (fp_rect (start -1.5 -0.8) (end 1.5 0.8) (stroke (width 0.05) (type solid)) (fill none) (layer "F.CrtYd"))
    (pad "1" smd rect (at -0.8 0) (size 0.8 1) (layers "F.Cu" "F.Mask") (net {nets[a]} "{a}"))
    (pad "2" smd rect (at 0.8 0) (size 0.8 1) (layers "F.Cu" "F.Mask") (net {nets[b]} "{b}")))
"""
BOARD += ")\n"


def fail(msg: str) -> None:
    print("FAIL:", msg)
    sys.exit(1)


def build(tm: pathlib.Path, work: pathlib.Path, name: str) -> pathlib.Path:
    src = work / name / "in"
    if src.parent.exists():
        shutil.rmtree(src.parent)
    src.mkdir(parents=True)
    (src / "b.kicad_pcb").write_text(BOARD)
    out = work / name / "out"
    cmd = [str(tm), "build", str(src / "b.kicad_pcb"), "-o", str(out), "--outline", "20x14", "--centre", "J1", "--keep-in-mm", "1",
           "--planes", "B.Cu=GND", "--rf-nets", "", "--place-time", "60", "--route-work", "2000000", "--route-time", "60",
           "--threads", "2", "--no-drc"]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    if p.returncode != 0:
        print(p.stdout[-3000:], p.stderr[-3000:])
        for log in sorted(out.glob("*/*.log")):
            print("---", log, "\n", log.read_text()[-2000:])
        fail(f"build exit {p.returncode}")
    return out


def main() -> int:
    tm, work = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
    out = build(tm, work, "a")
    summary = json.loads((out / "build.json").read_text())
    steps = {s["step"]: s for s in summary["steps"]}
    if list(steps) != ["setup", "place", "route", "silk", "drc"]:
        fail(f"steps {list(steps)}")
    for s in ("setup", "place", "route", "silk"):
        if steps[s]["exit"] != 0:
            fail(f"step {s} exit {steps[s]['exit']}")
    if steps["drc"].get("skipped") != "--no-drc":
        fail("drc not skipped")
    result = (out / "b.kicad_pcb").read_text()
    if not re.search(r'\(gr_rect \(start 40 43\) \(end 60 57\)[^\n]*"Edge.Cuts"', result):
        fail("no 20 x 14 mm outline centred on J1")
    if len(re.findall(r'\(name "keep_in"\)', result)) != 4 or '(name "GND_B_Cu")' not in result:
        fail("keep-in strips or the plane missing")
    j1 = result[result.rfind("(footprint", 0, result.index('"Reference" "J1"')):result.index('"Reference" "J1"')]
    if "(locked yes)" not in j1 or "(at 50 50)" not in j1:
        fail("J1 is not locked in place")
    for m in re.finditer(r'\(footprint "R"[^\n]*\n?\s*(?:\(locked yes\)\s*)?\(at ([\d.\-]+) ([\d.\-]+)', result):
        x, y = float(m.group(1)), float(m.group(2))
        if not (41 + 1.5 <= x <= 59 - 1.5 and 44 + 0.8 <= y <= 56 - 0.8):
            fail(f"a resistor at ({x}, {y}) is outside the keep-in")
    d = subprocess.run([str(tm), "drc", str(out / "b.kicad_pcb"), "--refill-zones", "--json", str(work / "a" / "drc.json")], capture_output=True, text=True)
    rep = json.loads((work / "a" / "drc.json").read_text())
    if rep.get("unconnected_items"):
        fail(f"{len(rep['unconnected_items'])} unconnected after the build (drc exit {d.returncode})")
    again = build(tm, work, "b")
    if (again / "b.kicad_pcb").read_bytes() != (out / "b.kicad_pcb").read_bytes():
        fail("a second build gave a different board")
    print("ok: build placed, routed and tidied the board; deterministic")
    return 0


if __name__ == "__main__":
    sys.exit(main())
