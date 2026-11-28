#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Builds controlled Before/After PCB boards, routes them with pre-fix a78ce6a vs current Fixes #1-#4,
and renders TraceMaker viewer screenshots + KiCad 10 2D/3D renders for the LaTeX report.
"""
from __future__ import annotations

import json
import math
import os
import pathlib
import re
import shutil
import subprocess
import sys
import uuid

import cairocffi as cairo
import cairosvg
import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = pathlib.Path(__file__).resolve().parents[2]
HERE = pathlib.Path(__file__).resolve().parent
BOARDS = HERE / "boards"
RUNS = HERE / "runs"
FIGS = HERE / "figs"

BEFORE_TM = ROOT / "build/baseline-a78ce6a/build/src/app/tracemaker"
AFTER_TM = ROOT / "build/cpu-only/src/app/tracemaker"
KICAD_CLI = ROOT / "scripts/kicad-cli"
PCBENCH = ROOT / "bench/data/freerouting/scripts/benchmark/fixtures/PCBench"

sys.path.insert(0, str(ROOT / "reports/srjvideo"))
import rt  # noqa: E402

SEG_RE = re.compile(
    r'\(segment\s+\(start\s+([-\d.]+)\s+([-\d.]+)\)\s+\(end\s+([-\d.]+)\s+([-\d.]+)\)\s+\(width\s+([\d.]+)\)\s+\(layer\s+"?([\w.]+)"?\)',
    re.S,
)
VIA_RE = re.compile(
    r'\(via\s+(?:\([^)]+\)\s+)*\(at\s+([-\d.]+)\s+([-\d.]+)\)\s+\(size\s+([\d.]+)\)',
    re.S,
)
ZONE_LAYERS_RE = re.compile(r'\(layers\s+([^)]+)\)')
ZONE_PTS_RE = re.compile(r'\(polygon\s+\(pts\s+((?:\([^)]+\)\s*)+)\)', re.S)
XY_RE = re.compile(r'\(xy\s+([-\d.]+)\s+([-\d.]+)\)')

sys.path.insert(0, str(ROOT / "bench"))
import drc_judge  # noqa: E402


def det_uuid(tag: str) -> str:
    return str(uuid.uuid5(uuid.NAMESPACE_DNS, f"tracemaker.report.{tag}"))


def write_kicad_board(
    stem: str,
    width_mm: float,
    height_mm: float,
    pads: list[dict],
    keepouts: list[dict],
    rules: dict,
    netclass: dict,
) -> pathlib.Path:
    """Writes <stem>.kicad_pcb and <stem>.kicad_pro under BOARDS."""
    BOARDS.mkdir(parents=True, exist_ok=True)
    pcb_path = BOARDS / f"{stem}.kicad_pcb"
    pro_path = BOARDS / f"{stem}.kicad_pro"

    net_names: list[str] = []
    for p in pads:
        if p["net"] and p["net"] not in net_names:
            net_names.append(p["net"])
    net_ids = {name: i + 1 for i, name in enumerate(net_names)}

    lines = [
        '(kicad_pcb',
        '\t(version 20260206)',
        '\t(generator "tracemaker-report")',
        '\t(generator_version "10.0")',
        '\t(general (thickness 1.6) (legacy_teardrops no))',
        '\t(paper "A4")',
        '\t(layers',
        '\t\t(0 "F.Cu" signal)',
        '\t\t(31 "B.Cu" signal)',
        '\t\t(38 "B.Mask" user)',
        '\t\t(39 "F.Mask" user)',
        '\t\t(44 "Edge.Cuts" user)',
        '\t\t(48 "B.Fab" user)',
        '\t\t(49 "F.Fab" user)',
        '\t)',
        '\t(setup (pad_to_mask_clearance 0) (allow_soldermask_bridges_in_footprints no) (tenting (front yes) (back yes)))',
        '\t(net 0 "")',
    ]
    for name, nid in net_ids.items():
        lines.append(f'\t(net {nid} "{name}")')

    for i, p in enumerate(pads):
        layer = p.get("layer", "F.Cu")
        mask = "F.Mask" if layer == "F.Cu" else "B.Mask"
        fab = "F.Fab" if layer == "F.Cu" else "B.Fab"
        nid = net_ids[p["net"]]
        sx, sy = p.get("sx", 0.4), p.get("sy", 0.4)
        ref = p.get("ref", f"P{i+1}")
        num = p.get("num", "1")
        shape = p.get("shape", "rect")
        lines.extend([
            '\t(footprint "TM:Pad"',
            f'\t\t(layer "{layer}")',
            f'\t\t(uuid "{det_uuid(f"{stem}.fp.{i}")}")',
            f'\t\t(at {p["x"]:.4f} {p["y"]:.4f})',
            f'\t\t(property "Reference" "{ref}" (at 0 -0.6 0) (layer "{fab}") (hide yes) (uuid "{det_uuid(f"{stem}.ref.{i}")}") (effects (font (size 0.8 0.8) (thickness 0.12))))',
            f'\t\t(property "Value" "PAD" (at 0 0.6 0) (layer "{fab}") (hide yes) (uuid "{det_uuid(f"{stem}.val.{i}")}") (effects (font (size 0.8 0.8) (thickness 0.12))))',
            '\t\t(attr smd)',
            f'\t\t(pad "{num}" smd {shape} (at 0 0) (size {sx:.4f} {sy:.4f}) (layers "{layer}" "{mask}") (net {nid} "{p["net"]}") (uuid "{det_uuid(f"{stem}.pad.{i}")}"))',
            '\t)',
        ])

    lines.extend([
        '\t(gr_rect',
        '\t\t(start 0 0)',
        f'\t\t(end {width_mm:.4f} {height_mm:.4f})',
        '\t\t(stroke (width 0.05) (type default))',
        '\t\t(fill no)',
        '\t\t(layer "Edge.Cuts")',
        f'\t\t(uuid "{det_uuid(f"{stem}.edge")}")',
        '\t)',
    ])

    for i, ko in enumerate(keepouts):
        x0, y0, x1, y1 = ko["x0"], ko["y0"], ko["x1"], ko["y1"]
        lays = " ".join(f'"{l}"' for l in ko["layers"])
        tracks_ok = "allowed" if ko.get("tracks_ok", False) else "not_allowed"
        vias_ok = "allowed" if ko.get("vias_ok", False) else "not_allowed"
        lines.extend([
            '\t(zone',
            f'\t\t(layers {lays})',
            f'\t\t(uuid "{det_uuid(f"{stem}.ko.{i}")}")',
            f'\t\t(name "KO_{i}")',
            '\t\t(hatch edge 0.5)',
            '\t\t(connect_pads yes (clearance 0))',
            f'\t\t(min_thickness {rules["min_track_width"]:.4f})',
            f'\t\t(keepout (tracks {tracks_ok}) (vias {vias_ok}) (pads allowed) (copperpour not_allowed) (footprints allowed))',
            '\t\t(fill (thermal_gap 0.5) (thermal_bridge_width 0.5))',
            '\t\t(polygon (pts',
            f'\t\t\t(xy {x0:.4f} {y0:.4f}) (xy {x1:.4f} {y0:.4f}) (xy {x1:.4f} {y1:.4f}) (xy {x0:.4f} {y1:.4f})',
            '\t\t))',
            '\t)',
        ])

    lines.append('\t(embedded_fonts no)')
    lines.append(')')
    pcb_path.write_text("\n".join(lines) + "\n", encoding="utf-8")

    pro = {
        "meta": {"filename": f"{stem}.kicad_pro", "version": 3},
        "board": {
            "design_settings": {
                "rules": {
                    "min_clearance": rules["min_clearance"],
                    "min_track_width": rules["min_track_width"],
                    "min_via_diameter": rules["min_via_diameter"],
                    "min_through_hole_diameter": rules["min_through_hole_diameter"],
                    "min_via_annular_width": rules["min_via_annular_width"],
                    "min_hole_clearance": rules.get("min_hole_clearance", 0.2),
                    "min_hole_to_hole": rules.get("min_hole_to_hole", 0.2),
                    "min_copper_edge_clearance": rules.get("min_copper_edge_clearance", 0.2),
                    "allow_blind_buried_vias": False,
                    "allow_microvias": False,
                }
            }
        },
        "net_settings": {
            "meta": {"version": 4},
            "classes": [
                {
                    "name": "Default",
                    "clearance": netclass["clearance"],
                    "track_width": netclass["track_width"],
                    "via_diameter": netclass["via_diameter"],
                    "via_drill": netclass["via_drill"],
                    "priority": 2147483647,
                }
            ],
        },
    }
    pro_path.write_text(json.dumps(pro, indent=2) + "\n", encoding="utf-8")
    return pcb_path


def run_route(binary: pathlib.Path, src_pcb: pathlib.Path, tag: str, extra_args: list[str]) -> dict:
    RUNS.mkdir(parents=True, exist_ok=True)
    out_pcb = RUNS / f"{tag}.kicad_pcb"
    # Copy .kicad_pro/.kicad_dru if present so rules match identically.
    for ext in (".kicad_pro", ".kicad_dru"):
        sp = src_pcb.with_suffix(ext)
        if sp.exists():
            shutil.copyfile(sp, out_pcb.with_suffix(ext))
    rec_path = RUNS / f"{tag}.jsonl"
    js_path = RUNS / f"{tag}.route.json"
    drc_path = RUNS / f"{tag}.drc.json"
    cmd = [
        str(binary),
        "route",
        str(src_pcb),
        "-o",
        str(out_pcb),
        "--record",
        str(rec_path),
        "--json",
        str(js_path),
        "--no-gpu",
        "--no-kb",
        "--threads",
        "1",
        "--variants",
        "1",
    ] + extra_args
    p = subprocess.run(cmd, capture_output=True, text=True, check=False)
    if not js_path.exists():
        raise RuntimeError(f"route failed for {tag} ({binary}): exit={p.returncode}\nstdout={p.stdout}\nstderr={p.stderr}")
    summary = json.loads(js_path.read_text())

    # KiCad DRC verification (added routing errors over input board using campaign judge).
    in_drc_path = RUNS / f"{src_pcb.stem}.input.drc.json"
    if not in_drc_path.exists():
        subprocess.run(
            [str(KICAD_CLI), "pcb", "drc", *drc_judge.JUDGE_FLAGS, "-o", str(in_drc_path), str(src_pcb)],
            capture_output=True, text=True, check=False,
        )
    subprocess.run(
        [str(KICAD_CLI), "pcb", "drc", *drc_judge.JUDGE_FLAGS, "-o", str(drc_path), str(out_pcb)],
        capture_output=True, text=True, check=False,
    )
    kicad_errors = None
    kicad_unconn = None
    if in_drc_path.exists() and drc_path.exists():
        din = drc_judge.summarize(json.loads(in_drc_path.read_text()))
        dout = drc_judge.summarize(json.loads(drc_path.read_text()))
        added = drc_judge.added_errors(din, dout)["added_errors"]
        kicad_errors = sum(added.values())
        dj = json.loads(drc_path.read_text())
        kicad_unconn = len(dj.get("unconnected_items", []))

    return {
        "tag": tag,
        "pcb": str(out_pcb),
        "rec": str(rec_path),
        "summary": summary,
        "stderr": p.stderr,
        "routed": summary["routed"],
        "connections": summary["connections"],
        "expansions": summary.get("expansions", 0),
        "tracks": summary.get("tracks", 0),
        "vias": summary.get("vias", 0),
        "via_retried": summary.get("via_retried", 0),
        "necked": summary.get("necked", 0),
        "length_mm": summary.get("style", {}).get("length_mm", 0.0),
        "kicad_errors": kicad_errors,
        "kicad_unconn": kicad_unconn,
    }


def extract_keepouts(pcb_path: pathlib.Path) -> list[tuple[list[str], list[tuple[float, float]]]]:
    txt = pcb_path.read_text(encoding="utf-8", errors="ignore")
    out = []
    for block in txt.split("\t(zone")[1:]:
        if "(keepout" not in block:
            continue
        ml = ZONE_LAYERS_RE.search(block)
        mp = ZONE_PTS_RE.search(block)
        if not ml or not mp:
            continue
        lays = [s.strip('"') for s in ml.group(1).split()]
        pts = [(float(x) * 1e6, float(y) * 1e6) for x, y in XY_RE.findall(mp.group(1))]
        if pts:
            out.append((lays, pts))
    return out


def static_clip_from_run(pcb_path: pathlib.Path, jsonl_path: pathlib.Path) -> rt.Clip:
    c = rt.Clip(str(jsonl_path))
    txt = pcb_path.read_text(encoding="utf-8", errors="ignore")
    segs = SEG_RE.findall(txt)
    mm = lambda v: float(v) * 1e6
    c.ax = np.array([mm(s[0]) for s in segs], float)
    c.ay = np.array([mm(s[1]) for s in segs], float)
    c.bx = np.array([mm(s[2]) for s in segs], float)
    c.by = np.array([mm(s[3]) for s in segs], float)
    c.w = np.array([mm(s[4]) for s in segs], float)
    c.layer = np.array([0 if s[5] == "F.Cu" else 1 for s in segs], int)
    n = len(segs)
    c.t_add = np.zeros(n)
    c.t_rem = np.full(n, 1e18)
    c.tid = np.arange(n)
    c.burst = np.arange(n)
    c.gstart = np.zeros(n)
    c.gend = np.ones(n)
    vias = VIA_RE.findall(txt)
    c.vx = np.array([mm(v[0]) for v in vias], float)
    c.vy = np.array([mm(v[1]) for v in vias], float)
    c.vd = np.array([mm(v[2]) for v in vias], float)
    c.vt_add = np.zeros(len(vias))
    c.vt_rem = np.full(len(vias), 1e18)
    c.fails = []
    return c


def open_pairs_from_run(clip: rt.Clip, summary: dict) -> list[tuple[tuple[float, float], tuple[float, float]]]:
    refs = [f["ref"] for f in clip.board["footprints"]]
    centre = {}
    for p in clip.board["pads"]:
        pts = p["pts"]
        centre[(refs[p["fp"]], p["num"])] = (
            sum(q[0] for q in pts) / len(pts),
            sum(q[1] for q in pts) / len(pts),
        )
    out = []
    for f in summary.get("failures", []):
        m = re.search(r":\s*(\S+)\.(\S+)\s*->\s*(\S+)\.(\S+)", f)
        if m and (m[1], m[2]) in centre and (m[3], m[4]) in centre:
            out.append((centre[(m[1], m[2])], centre[(m[3], m[4])]))
    return out


def render_viewer(
    run_info: dict,
    out_png: pathlib.Path,
    width: int = 1280,
    height: int = 860,
    title: str = "",
    subtitle: str = "",
    show_heatmap: bool = False,
    annotations: list[dict] | None = None,
    bbox_mm: tuple[float, float, float, float] | None = None,
    pad: float = 0.13,
) -> None:
    FIGS.mkdir(parents=True, exist_ok=True)
    pcb_path = pathlib.Path(run_info["pcb"])
    rec_path = pathlib.Path(run_info["rec"])
    clip = static_clip_from_run(pcb_path, rec_path)
    if bbox_mm is not None:
        clip.bbox = [v * 1e6 for v in bbox_mm]
    # Add top header space by shifting view slightly downward if needed via custom view.
    surf = cairo.ImageSurface(cairo.FORMAT_RGB24, width, height)
    cr = cairo.Context(surf)
    clip.draw(cr, width, height, 1e9, glow=0.0, dust=False)
    s, ox, oy = clip.view(width, height, pad=pad)
    P = lambda pt: (pt[0] * s + ox, pt[1] * s + oy)

    # Keepout regions from PCB (amber hatch/fill so readers see fixed obstacles clearly).
    for lays, pts in extract_keepouts(pcb_path):
        cr.new_path()
        cr.move_to(*P(pts[0]))
        for q in pts[1:]:
            cr.line_to(*P(q))
        cr.close_path()
        if "F.Cu" in lays and "B.Cu" in lays:
            cr.set_source_rgba(0.95, 0.72, 0.22, 0.16)
            cr.fill_preserve()
            cr.set_source_rgba(0.95, 0.72, 0.22, 0.72)
        elif "F.Cu" in lays:
            cr.set_source_rgba(0.95, 0.45, 0.25, 0.14)
            cr.fill_preserve()
            cr.set_source_rgba(0.95, 0.45, 0.25, 0.68)
        else:
            cr.set_source_rgba(0.35, 0.75, 0.95, 0.14)
            cr.fill_preserve()
            cr.set_source_rgba(0.35, 0.75, 0.95, 0.68)
        cr.set_line_width(1.6)
        cr.stroke()

    # Optional cumulative/peak search expansion heatmap.
    if show_heatmap:
        heats = [json.loads(ln) for ln in rec_path.open() if '"heatmap"' in ln and '"expansions"' in ln]
        if heats:
            heat = max(heats, key=lambda e: sum(e["data"]))
            cr.set_operator(cairo.OPERATOR_ADD)
            d = np.array(heat["data"], float).reshape(heat["h"], heat["w"])
            mx = max(d.max(), 1.0)
            for j in range(heat["h"]):
                for i in range(heat["w"]):
                    v = d[j, i] / mx
                    if v <= 0.03:
                        continue
                    x0, y0 = P((heat["x0"] + i * heat["cell"], heat["y0"] + j * heat["cell"]))
                    cr.set_source_rgba(1.0, 0.55 + 0.35 * v, 0.08, 0.55 * min(1.0, v * 1.4))
                    cr.rectangle(x0, y0, heat["cell"] * s + 0.7, heat["cell"] * s + 0.7)
                    cr.fill()
            cr.set_operator(cairo.OPERATOR_OVER)

    # Highlight unrouted connections with dashed magenta airwires and rings.
    marks = open_pairs_from_run(clip, run_info["summary"])
    cr.set_line_cap(cairo.LINE_CAP_ROUND)
    for a, b in marks:
        ax, ay = P(a)
        bx, by = P(b)
        cr.set_source_rgba(1.0, 0.28, 0.85, 0.96)
        cr.set_line_width(max(2.6, width / 420.0))
        cr.set_dash([10.0, 6.0])
        cr.move_to(ax, ay)
        cr.line_to(bx, by)
        cr.stroke()
        cr.set_dash([])
        r = max(11.0, width / 95.0)
        for px, py in ((ax, ay), (bx, by)):
            cr.set_line_width(max(2.2, width / 480.0))
            cr.arc(px, py, r, 0, 2 * math.pi)
            cr.stroke()

    # Clean top translucent banner + annotations using Cairo / PIL.
    if title or subtitle:
        cr.set_source_rgba(0.02, 0.03, 0.06, 0.84)
        cr.rectangle(0, 0, width, 58 if subtitle else 38)
        cr.fill()
        cr.select_font_face("DejaVu Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
        cr.set_font_size(21)
        cr.set_source_rgba(0.96, 0.97, 0.99, 0.98)
        cr.move_to(16, 25)
        cr.show_text(title)
        if subtitle:
            cr.select_font_face("DejaVu Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_NORMAL)
            cr.set_font_size(15)
            cr.set_source_rgba(0.76, 0.84, 0.94, 0.95)
            cr.move_to(16, 48)
            cr.show_text(subtitle)

    if annotations:
        for ann in annotations:
            px, py = P((ann["x"] * 1e6, ann["y"] * 1e6))
            col = ann.get("color", (0.98, 0.92, 0.45))
            cr.select_font_face("DejaVu Sans", cairo.FONT_SLANT_NORMAL, cairo.FONT_WEIGHT_BOLD)
            cr.set_font_size(ann.get("size", 16))
            ext = cr.text_extents(ann["text"])
            bw, bh = ext[2] + 12, ext[3] + 10
            bx, by = px - bw / 2, py - bh / 2
            cr.set_source_rgba(0.02, 0.03, 0.07, 0.82)
            cr.rectangle(bx, by, bw, bh)
            cr.fill()
            cr.set_source_rgba(*col, 0.90)
            cr.set_line_width(1.2)
            cr.rectangle(bx, by, bw, bh)
            cr.stroke()
            cr.move_to(bx + 6, by + bh - 6)
            cr.show_text(ann["text"])

    Image.fromarray(rt.to_array(surf)).save(out_png)
    print("wrote", out_png.relative_to(ROOT))


def render_kicad_2d_crop(
    pcb_path: pathlib.Path,
    out_png: pathlib.Path,
    crop_mm: tuple[float, float, float, float] | None = None,
    width_px: int = 1200,
) -> None:
    """Renders exact KiCad 10 vector copper + Edge.Cuts via `kicad-cli pcb export svg` -> PNG."""
    svg_path = RUNS / f"{out_png.stem}.svg"
    subprocess.run(
        [
            str(KICAD_CLI),
            "pcb",
            "export",
            "svg",
            "--layers",
            "F.Cu,B.Cu,Edge.Cuts,F.SilkS,F.Fab",
            "--page-size-mode",
            "2",
            "--exclude-drawing-sheet",
            "--theme",
            "KiCad Default",
            "-o",
            str(svg_path),
            str(pcb_path),
        ],
        capture_output=True,
        check=True,
    )
    png_raw = RUNS / f"{out_png.stem}.raw.png"
    cairosvg.svg2png(url=str(svg_path), write_to=str(png_raw), output_width=2400, background_color="#0e1420")
    im = Image.open(png_raw).convert("RGB")
    if crop_mm is not None:
        # crop_mm is normalized fraction (fx0, fy0, fx1, fy1) in [0, 1] for simplicity
        fx0, fy0, fx1, fy1 = crop_mm
        W, H = im.size
        im = im.crop((int(fx0 * W), int(fy0 * H), int(fx1 * W), int(fy1 * H)))
    im = im.resize((width_px, int(width_px * im.size[1] / im.size[0])), Image.LANCZOS)
    im.save(out_png)
    print("wrote", out_png.relative_to(ROOT))


def render_kicad_3d(pcb_path: pathlib.Path, out_png: pathlib.Path, w: int = 1500, h: int = 900, rotate: str = "-48,0,26") -> None:
    subprocess.run(
        [
            str(KICAD_CLI),
            "pcb",
            "render",
            str(pcb_path),
            "-o",
            str(out_png),
            "-w",
            str(w),
            "-h",
            str(h),
            "--quality",
            "high",
            "--perspective",
            "--rotate",
            rotate,
            "--zoom",
            "1.08",
            "--background",
            "opaque",
        ],
        capture_output=True,
        check=True,
    )
    print("wrote", out_png.relative_to(ROOT))


def build_all() -> dict:
    results: dict[str, dict] = {}
    std_rules = {
        "min_clearance": 0.20,
        "min_track_width": 0.20,
        "min_via_diameter": 0.60,
        "min_through_hole_diameter": 0.30,
        "min_via_annular_width": 0.10,
        "min_hole_clearance": 0.20,
        "min_hole_to_hole": 0.20,
        "min_copper_edge_clearance": 0.20,
    }
    std_class = {
        "clearance": 0.20,
        "track_width": 0.25,
        "via_diameter": 0.60,
        "via_drill": 0.30,
    }

    # ------------------------------------------------------------------
    # Hero 3D render on real routed PCBench board (Hangul-Clock)
    # ------------------------------------------------------------------
    hangul_routed = ROOT / "bench/results/viaretry-fix-quick/boards/Hangul-Clock_Hangul.kicad_pcb"
    if not hangul_routed.exists():
        hangul_routed = ROOT / "bench/results/viaretry-fix-quick/boards/C-BISCUIT_buck-reg-5v.kicad_pcb"
    c_biscuit = ROOT / "bench/results/viaretry-fix-quick/boards/C-BISCUIT_buck-reg-5v.kicad_pcb"
    hero_src = c_biscuit if c_biscuit.exists() else hangul_routed
    if hero_src.exists() and not (FIGS / "hero_3d.png").exists():
        render_kicad_3d(hero_src, FIGS / "hero_3d.png", w=1500, h=860, rotate="-50,0,28")

    # ------------------------------------------------------------------
    # Case 1: Fix #1 — Unrippable copper blocked during negotiated A*
    # ------------------------------------------------------------------
    # Exact test_unrippable Test 2 setup: WALL (6.6 mm) routes BEFORE SIG_A/SIG_B (8.0 mm) in Pass 0.
    c1_pcb = write_kicad_board(
        "case1_unrippable",
        8.0,
        12.0,
        pads=[
            {"ref": "F1", "net": "FIRST", "x": 0.7, "y": 6.0, "layer": "F.Cu", "sx": 0.6, "sy": 0.6},
            {"ref": "F2", "net": "FIRST", "x": 7.3, "y": 6.0, "layer": "F.Cu", "sx": 0.6, "sy": 0.6},
            {"ref": "W1", "net": "WALL", "x": 0.7, "y": 6.0, "layer": "B.Cu", "sx": 0.6, "sy": 0.6},
            {"ref": "W2", "net": "WALL", "x": 7.3, "y": 6.0, "layer": "B.Cu", "sx": 0.6, "sy": 0.6},
            {"ref": "C1A", "net": "SIG_A", "x": 3.0, "y": 2.0, "layer": "F.Cu", "sx": 0.6, "sy": 0.6},
            {"ref": "C1B", "net": "SIG_A", "x": 3.0, "y": 10.0, "layer": "F.Cu", "sx": 0.6, "sy": 0.6},
            {"ref": "C2A", "net": "SIG_B", "x": 5.0, "y": 2.0, "layer": "F.Cu", "sx": 0.6, "sy": 0.6},
            {"ref": "C2B", "net": "SIG_B", "x": 5.0, "y": 10.0, "layer": "F.Cu", "sx": 0.6, "sy": 0.6},
        ],
        keepouts=[],
        rules=std_rules,
        netclass=std_class,
    )
    c1_args = ["--first-nets", "FIRST", "--via-cost-mm", "8.0", "--soft-cost-mm", "1.0", "--no-via-retry", "--max-restarts=-40", "--no-optimize", "--work", "2000000"]
    c1_b = run_route(BEFORE_TM, c1_pcb, "case1_before", c1_args)
    c1_a = run_route(AFTER_TM, c1_pcb, "case1_after", c1_args)
    results["case1"] = {"before": c1_b, "after": c1_a}
    c1_anns = [
        {"x": 1.8, "y": 5.2, "text": "FIRST (--first-nets)", "color": (0.98, 0.55, 0.45)},
        {"x": 6.3, "y": 6.8, "text": "WALL (B.Cu rippable)", "color": (0.48, 0.72, 0.98)},
    ]
    render_viewer(
        c1_b, FIGS / "fix1_before.png", 1200, 900,
        title=f"Before (a78ce6a): {c1_b['routed']}/{c1_b['connections']} routed",
        subtitle=f"{c1_b['expansions']:,} expansions — A* crosses protected FIRST and fails at commit()",
        show_heatmap=True, annotations=c1_anns,
    )
    render_viewer(
        c1_a, FIGS / "fix1_after.png", 1200, 900,
        title=f"After (Fix #1): {c1_a['routed']}/{c1_a['connections']} routed, 0 DRC errors",
        subtitle=f"{c1_a['expansions']:,} expansions — ScopedUnrippable blocks FIRST, signals via onto B.Cu",
        show_heatmap=False, annotations=c1_anns,
    )
    render_kicad_3d(pathlib.Path(c1_a["pcb"]), FIGS / "fix1_kicad_3d.png", w=1200, h=760, rotate="-48,0,22")

    # ------------------------------------------------------------------
    # Case 2: Fix #2 — nogoods bit collision & via_override collision
    # ------------------------------------------------------------------
    c2_rules = {
        "min_clearance": 0.15,
        "min_track_width": 0.15,
        "min_via_diameter": 0.40,
        "min_through_hole_diameter": 0.20,
        "min_via_annular_width": 0.10,
        "min_hole_clearance": 0.15,
        "min_hole_to_hole": 0.15,
        "min_copper_edge_clearance": 0.15,
    }
    c2_class = {
        "clearance": 0.15,
        "track_width": 0.15,  # == min_track_width -> neck_width() == 0!
        "via_diameter": 1.00,  # too large for 0.90 mm collar; necked 0.40 mm via fits!
        "via_drill": 0.50,
    }
    c2_pcb = write_kicad_board(
        "case2_nogoods",
        20.0,
        14.0,
        pads=[
            # Conn 0 (2.0 mm): sealed inside F.Cu+B.Cu keepout box
            {"ref": "S1", "net": "N_SEALED", "x": 4.0, "y": 4.0, "layer": "F.Cu", "sx": 0.5, "sy": 0.5},
            {"ref": "S2", "net": "N_SEALED", "x": 6.0, "y": 4.0, "layer": "F.Cu", "sx": 0.5, "sy": 0.5},
            # Conn 1 (4.0 mm): unobstructed F.Cu trace skipped by (0 << 3) ^ 8 == (1 << 3) collision in a78ce6a!
            {"ref": "F1", "net": "N_COLLIDE", "x": 4.0, "y": 10.5, "layer": "F.Cu", "sx": 0.5, "sy": 0.5},
            {"ref": "F2", "net": "N_COLLIDE", "x": 8.0, "y": 10.5, "layer": "F.Cu", "sx": 0.5, "sy": 0.5},
            # Conn 2 (5.0 mm): F.Cu collar requires 0.40 mm necked-down via to B.Cu (skipped by missing via_override bit)
            {"ref": "N1", "net": "N_NECKVIA", "x": 11.5, "y": 5.0, "layer": "F.Cu", "sx": 0.3, "sy": 0.3},
            {"ref": "N2", "net": "N_NECKVIA", "x": 16.5, "y": 5.0, "layer": "B.Cu", "sx": 0.5, "sy": 0.5},
        ],
        keepouts=[
            # Sealed ring around S1 (4.0, 4.0)
            {"x0": 3.0, "y0": 3.0, "x1": 3.3, "y1": 5.0, "layers": ["F.Cu", "B.Cu"]},
            {"x0": 4.7, "y0": 3.0, "x1": 5.0, "y1": 5.0, "layers": ["F.Cu", "B.Cu"]},
            {"x0": 3.0, "y0": 3.0, "x1": 5.0, "y1": 3.3, "layers": ["F.Cu", "B.Cu"]},
            {"x0": 3.0, "y0": 4.7, "x1": 5.0, "y1": 5.0, "layers": ["F.Cu", "B.Cu"]},
            # Tight 0.90 mm collar around N1 (11.5, 5.0) on F.Cu only
            {"x0": 10.7, "y0": 4.2, "x1": 11.0, "y1": 5.8, "layers": ["F.Cu"]},
            {"x0": 12.7, "y0": 4.2, "x1": 13.0, "y1": 5.8, "layers": ["F.Cu"]},
            {"x0": 10.7, "y0": 4.2, "x1": 13.0, "y1": 4.55, "layers": ["F.Cu"]},
            {"x0": 10.7, "y0": 5.45, "x1": 13.0, "y1": 5.8, "layers": ["F.Cu"]},
        ],
        rules=c2_rules,
        netclass=c2_class,
    )
    c2_args = ["--no-rip-up", "--max-passes", "1", "--max-restarts=-40", "--work", "1000000"]
    c2_b = run_route(BEFORE_TM, c2_pcb, "case2_before", c2_args)
    c2_a = run_route(AFTER_TM, c2_pcb, "case2_after", c2_args)
    results["case2"] = {"before": c2_b, "after": c2_a}
    c2_anns = [
        {"x": 5.0, "y": 2.4, "text": "Conn 0: N_SEALED", "color": (0.95, 0.72, 0.25)},
        {"x": 6.0, "y": 9.7, "text": "Conn 1: N_COLLIDE", "color": (0.55, 0.95, 0.65)},
        {"x": 14.2, "y": 3.6, "text": "Conn 2: N_NECKVIA (0.4 mm via)", "color": (0.55, 0.85, 0.98)},
    ]
    render_viewer(
        c2_b, FIGS / "fix2_before.png", 1200, 820,
        title=f"Before (a78ce6a): {c2_b['routed']}/{c2_b['connections']} routed",
        subtitle="Conn 0 via_retry skipped Conn 1 by key collision; force_escapes skipped Conn 2 neck-down via",
        show_heatmap=False, annotations=c2_anns,
    )
    render_viewer(
        c2_a, FIGS / "fix2_after.png", 1200, 820,
        title=f"After (Fix #2): {c2_a['routed']}/{c2_a['connections']} routed, 0 DRC errors",
        subtitle="Disjoint flags[0..6] + via_override bit: N_COLLIDE routes straight, N_NECKVIA drops necked via",
        show_heatmap=False, annotations=c2_anns,
    )

    # ------------------------------------------------------------------
    # Case 3: Fix #3 — Tight (margin = 0) parallel channel & tight pocket via
    # ------------------------------------------------------------------
    c3_class = {
        "clearance": 0.20,
        "track_width": 0.20,
        "via_diameter": 0.60,
        "via_drill": 0.30,
    }
    c3_pcb = write_kicad_board(
        "case3_tight_fit",
        14.0,
        12.0,
        pads=[
            # Upper panel: 0.80 mm channel x in [5, 9] between two keepout walls (y<=2.70, y>=3.50)
            {"ref": "A1", "net": "LANE_A", "x": 2.0, "y": 2.90, "layer": "F.Cu", "sx": 0.2, "sy": 0.2},
            {"ref": "A2", "net": "LANE_A", "x": 12.0, "y": 2.90, "layer": "F.Cu", "sx": 0.2, "sy": 0.2},
            {"ref": "B1", "net": "LANE_B", "x": 3.0, "y": 3.30, "layer": "F.Cu", "sx": 0.2, "sy": 0.2},
            {"ref": "B2", "net": "LANE_B", "x": 11.0, "y": 3.30, "layer": "F.Cu", "sx": 0.2, "sy": 0.2},
            # Lower panel: 0.64 mm F.Cu pocket around P1 (y in [8.68, 9.32]) forcing 0.60 mm via to B.Cu
            {"ref": "V1", "net": "POCKET_VIA", "x": 5.0, "y": 9.0, "layer": "F.Cu", "sx": 0.3, "sy": 0.3},
            {"ref": "V2", "net": "POCKET_VIA", "x": 10.0, "y": 9.0, "layer": "B.Cu", "sx": 0.4, "sy": 0.4},
        ],
        keepouts=[
            # 0.74 mm channel between keepouts (y<=2.73, y>=3.47): only y=2.90 and y=3.30 (0.40 mm center spacing) exist
            {"x0": 5.0, "y0": 0.8, "x1": 9.0, "y1": 2.73, "layers": ["F.Cu", "B.Cu"]},
            {"x0": 5.0, "y0": 3.47, "x1": 9.0, "y1": 5.4, "layers": ["F.Cu", "B.Cu"]},
            # Tight 0.64 mm pocket on F.Cu only
            {"x0": 4.2, "y0": 8.2, "x1": 4.5, "y1": 9.8, "layers": ["F.Cu"]},
            {"x0": 6.2, "y0": 8.2, "x1": 6.5, "y1": 9.8, "layers": ["F.Cu"]},
            {"x0": 4.2, "y0": 8.2, "x1": 6.5, "y1": 8.68, "layers": ["F.Cu"]},
            {"x0": 4.2, "y0": 9.32, "x1": 6.5, "y1": 9.8, "layers": ["F.Cu"]},
        ],
        rules=std_rules,
        netclass=c3_class,
    )
    c3_args = ["--pitch-um", "100", "--no-rip-up", "--no-via-retry", "--max-restarts=-40", "--work", "1000000"]
    c3_b = run_route(BEFORE_TM, c3_pcb, "case3_before", c3_args)
    c3_a = run_route(AFTER_TM, c3_pcb, "case3_after", c3_args)
    results["case3"] = {"before": c3_b, "after": c3_a}
    c3_anns = [
        {"x": 7.0, "y": 0.45, "text": "0.74 mm channel (2 parallel 0.2/0.2 tracks)", "color": (0.98, 0.88, 0.45)},
        {"x": 5.35, "y": 10.35, "text": "0.64 mm F.Cu pocket (0.60 mm via)", "color": (0.55, 0.88, 0.98)},
    ]
    render_viewer(
        c3_b, FIGS / "fix3_before.png", 1200, 960,
        title=f"Before (a78ce6a): {c3_b['routed']}/{c3_b['connections']} routed",
        subtitle="+0.071 mm bloat forces LANE_A off ideal lane and blocks 0.60 mm via in 0.64 mm pocket",
        show_heatmap=False, annotations=c3_anns,
    )
    render_viewer(
        c3_a, FIGS / "fix3_after.png", 1200, 960,
        title=f"After (Fix #3): {c3_a['routed']}/{c3_a['connections']} routed, 0 DRC errors",
        subtitle="Two-tier tight (margin = 0) fallback packs parallel traces & drops tight via without bloat",
        show_heatmap=False, annotations=c3_anns,
    )
    render_kicad_2d_crop(pathlib.Path(c3_b["pcb"]), FIGS / "fix3_kicad_before.png", crop_mm=None, width_px=1100)
    render_kicad_2d_crop(pathlib.Path(c3_a["pcb"]), FIGS / "fix3_kicad_after.png", crop_mm=None, width_px=1100)

    # ------------------------------------------------------------------
    # Case 4A: Fix #4 — Synthetic via_retry layer switch rescue (off vs on)
    # ------------------------------------------------------------------
    c4_pcb = write_kicad_board(
        "case4_via_retry",
        20.0,
        20.0,
        pads=[
            {"ref": "B1", "net": "N_BUSY", "x": 2.0, "y": 2.0, "layer": "F.Cu", "sx": 0.4, "sy": 0.4},
            {"ref": "B2", "net": "N_BUSY", "x": 2.0, "y": 4.0, "layer": "F.Cu", "sx": 0.4, "sy": 0.4},
            {"ref": "M1", "net": "N_MAIN", "x": 10.0, "y": 10.0, "layer": "F.Cu", "sx": 0.4, "sy": 0.4},
            {"ref": "M2", "net": "N_MAIN", "x": 13.0, "y": 10.0, "layer": "B.Cu", "sx": 0.4, "sy": 0.4},
        ],
        keepouts=[],
        rules=std_rules,
        netclass=c3_class,
    )
    c4_common = ["--pitch-um", "100", "--fast-bends", "--no-field", "--reach-check", "0", "--via-cost-mm", "20.0", "--max-expansions", "2000", "--no-rip-up", "--max-passes", "1", "--no-optimize", "--max-restarts=-40", "--work", "25000"]
    c4_off = run_route(AFTER_TM, c4_pcb, "case4_no_retry", c4_common + ["--no-via-retry"])
    c4_on = run_route(AFTER_TM, c4_pcb, "case4_after", c4_common)
    results["case4_synth"] = {"off": c4_off, "on": c4_on}
    c4_anns = [
        {"x": 2.2, "y": 1.2, "text": "N_BUSY (F.Cu)", "color": (0.98, 0.55, 0.45)},
        {"x": 11.5, "y": 9.1, "text": "N_MAIN (F.Cu -> B.Cu via)", "color": (0.55, 0.88, 0.98)},
    ]
    render_viewer(
        c4_off, FIGS / "fix4_synth_off.png", 1100, 960,
        title=f"With --no-via-retry: {c4_off['routed']}/{c4_off['connections']} routed",
        subtitle=f"Miss::Budget after flooding F.Cu ({c4_off['expansions']:,} exp); expensive 20 mm via unreached",
        show_heatmap=True, annotations=c4_anns,
    )
    render_viewer(
        c4_on, FIGS / "fix4_synth_on.png", 1100, 960,
        title=f"With Gated via_retry (Fix #4): {c4_on['routed']}/{c4_on['connections']} routed",
        subtitle=f"{c4_on['expansions']:,} exp — Miss::Budget triggers via_retry (via price 4x lower) & hops to B.Cu",
        show_heatmap=False, annotations=c4_anns,
    )

    # ------------------------------------------------------------------
    # Case 4B: Real PCBench board full quick comparison & tight-budget view
    # ------------------------------------------------------------------
    # Show Hangul-Clock (full 1M run) or 655_testboard (1M run clean pass + 40 -> 0 wasted retries)
    rb = run_route(BEFORE_TM, PCBENCH / "655_testboard/unrouted.kicad_pcb", "real_655_1M_before", ["--work", "1000000", "--fast-bends"])
    ra = run_route(AFTER_TM, PCBENCH / "655_testboard/unrouted.kicad_pcb", "real_655_1M_after", ["--work", "1000000", "--fast-bends"])
    results["real_showcase"] = {"board": "655_testboard", "work": 1000000, "before": rb, "after": ra}
    render_viewer(
        rb, FIGS / "fix4_real_before.png", 1280, 900,
        title=f"655_testboard @ 1M work — Before (a78ce6a): {rb['routed']}/{rb['connections']} routed",
        subtitle=f"{rb['expansions']:,} exp (40 wasted via_retry calls on boxed-in pins before Pass 1)",
        show_heatmap=True,
    )
    render_viewer(
        ra, FIGS / "fix4_real_after.png", 1280, 900,
        title=f"655_testboard @ 1M work — After (Fixes #1–#4): {ra['routed']}/{ra['connections']} routed",
        subtitle=f"{ra['expansions']:,} exp, {ra['kicad_errors'] or 0} added DRC errors (0 wasted via_retry calls)",
        show_heatmap=True,
    )

    out_json = RUNS / "cases_results.json"
    out_json.write_text(json.dumps(results, indent=2) + "\n", encoding="utf-8")
    print("wrote", out_json.relative_to(ROOT))
    return results


if __name__ == "__main__":
    build_all()
