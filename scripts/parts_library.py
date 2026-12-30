#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Deterministically extract common component data from official KiCad libraries
and merge with docs/part_library.yaml into src/crules/parts_library.json.

Usage:
  scripts/parts_library.py --kicad-symbols DIR --kicad-footprints DIR
      Extract pinouts, datasheet URLs, descriptions, embedded footprint keep-outs,
      and exposed thermal pads from official KiCad libraries, merge with
      docs/part_library.yaml, and write src/crules/parts_library.json.

  scripts/parts_library.py --check
      Validate src/crules/parts_library.json against docs/part_library.yaml and
      src/crules/catalogue.json (offline; runs in ctest).
      Exit code 77 (ctest skipped) when PyYAML is not installed.
"""
from __future__ import annotations

import argparse
import json
import math
import pathlib
import re
import subprocess
import sys
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent
YAML_PATH = ROOT / "docs" / "part_library.yaml"
JSON_PATH = ROOT / "src" / "crules" / "parts_library.json"
CATALOGUE_PATH = ROOT / "src" / "crules" / "catalogue.json"

ALLOWED_LAYER_SCOPES = {"all", "same", "adjacent", "same_adjacent"}
ALLOWED_DISALLOW = {"tracks", "vias", "pads", "pour", "footprints"}


# ---- Minimal, deterministic S-expression parser for KiCad .kicad_sym / .kicad_mod ----

_TOKEN_RE = re.compile(r'\s*(?:(\()|(\))|"((?:[^"\\]|\\.)*)"|([^\s()]+))')


def parse_sexpr(text: str) -> list[Any]:
    stack: list[list[Any]] = [[]]
    pos = 0
    n = len(text)
    while pos < n:
        m = _TOKEN_RE.match(text, pos)
        if not m:
            break
        pos = m.end()
        lp, rp, qstr, atom = m.groups()
        if lp:
            lst: list[Any] = []
            stack[-1].append(lst)
            stack.append(lst)
        elif rp:
            if len(stack) > 1:
                stack.pop()
        elif qstr is not None:
            stack[-1].append(qstr.replace('\\"', '"').replace("\\\\", "\\"))
        elif atom is not None:
            stack[-1].append(atom)
    return stack[0]


def _child(node: list[Any], tag: str) -> list[Any] | None:
    for item in node[1:]:
        if isinstance(item, list) and item and item[0] == tag:
            return item
    return None


def _children(node: list[Any], tag: str) -> list[list[Any]]:
    return [item for item in node[1:] if isinstance(item, list) and item and item[0] == tag]


def _natural_pin_key(pin_num: str) -> tuple[int, int, str]:
    if pin_num.isdigit():
        return (0, int(pin_num), pin_num)
    m = re.match(r"^([A-Za-z]+)(\d+)$", pin_num)
    if m:
        return (1, int(m.group(2)), m.group(1).upper())
    return (2, 0, pin_num)


# ---- KiCad Symbol Extraction (.kicad_symdir / .kicad_sym) ----

def _find_symbol_file(sym_root: pathlib.Path, lib: str, name: str) -> pathlib.Path | None:
    p1 = sym_root / f"{lib}.kicad_symdir" / f"{name}.kicad_sym"
    if p1.is_file():
        return p1
    p2 = sym_root / f"{lib}.kicad_sym"
    if p2.is_file():
        return p2
    return None


def _load_symbol_node(sym_root: pathlib.Path, lib: str, name: str) -> list[Any]:
    path = _find_symbol_file(sym_root, lib, name)
    if path is None:
        raise FileNotFoundError(f"KiCad symbol not found: {lib}:{name} under {sym_root}")
    tree = parse_sexpr(path.read_text(encoding="utf-8"))
    if not tree or not isinstance(tree[0], list):
        raise ValueError(f"Invalid S-expression in {path}")
    for sym in _children(tree[0], "symbol"):
        if len(sym) >= 2 and sym[1] == name:
            return sym
    raise KeyError(f"Symbol {name!r} not found inside {path}")


def extract_kicad_symbol(sym_root: pathlib.Path, ref: str, _depth: int = 0) -> dict[str, Any]:
    if _depth > 8:
        raise RuntimeError(f"Cyclic (extends) chain resolving {ref}")
    lib, name = ref.split(":", 1)
    node = _load_symbol_node(sym_root, lib, name)

    base: dict[str, Any] = {
        "datasheet": "",
        "description": "",
        "keywords": "",
        "footprint": "",
        "pins": {},
    }
    ext = _child(node, "extends")
    if ext and len(ext) >= 2:
        parent_ref = ext[1] if ":" in str(ext[1]) else f"{lib}:{ext[1]}"
        base = extract_kicad_symbol(sym_root, parent_ref, _depth + 1)

    for prop in _children(node, "property"):
        if len(prop) < 3:
            continue
        k, v = str(prop[1]), str(prop[2]).strip()
        if k == "Datasheet" and v and v != "~":
            base["datasheet"] = v
        elif k == "Description" and v:
            base["description"] = v
        elif k == "ki_keywords" and v:
            base["keywords"] = v
        elif k == "Footprint" and v:
            base["footprint"] = v

    # Pins live in sub-symbols (<name>_<unit>_<style>) or directly inside the symbol.
    def collect_pins(n: list[Any]) -> None:
        for pin in _children(n, "pin"):
            ptype = str(pin[1]) if len(pin) >= 2 else "unspecified"
            nm_node = _child(pin, "name")
            num_node = _child(pin, "number")
            if not num_node or len(num_node) < 2:
                continue
            pnum = str(num_node[1])
            pname = str(nm_node[1]) if nm_node and len(nm_node) >= 2 else ""
            if pname == "~":
                pname = ""
            base["pins"][pnum] = {"name": pname, "type": ptype}
        for sub in _children(n, "symbol"):
            collect_pins(sub)

    collect_pins(node)
    return base


# ---- KiCad Footprint Extraction (.pretty / .kicad_mod) ----

def _classify_zone_layers(layers: list[str]) -> str:
    cu = [l for l in layers if l.endswith(".Cu") or l == "*.Cu"]
    if "*.Cu" in cu or len(cu) >= 4:
        return "all"
    if set(cu) == {"F.Cu", "B.Cu"}:
        return "all"
    if "F.Cu" in cu and "In1.Cu" in cu:
        return "same_adjacent"
    return "same"


def extract_kicad_footprint(fp_root: pathlib.Path, lib_id: str) -> dict[str, Any]:
    if ":" not in lib_id:
        return {}
    lib, name = lib_id.split(":", 1)
    path = fp_root / f"{lib}.pretty" / f"{name}.kicad_mod"
    if not path.is_file():
        return {}
    tree = parse_sexpr(path.read_text(encoding="utf-8"))
    if not tree or not isinstance(tree[0], list):
        return {}
    fp = tree[0]

    pad_nums: set[str] = set()
    exposed_pad: dict[str, Any] | None = None
    heatsink_vias = 0
    heatsink_drill_mm = 0.0
    max_ep_area = 0.0

    for pad in _children(fp, "pad"):
        if len(pad) < 4:
            continue
        pnum = str(pad[1])
        ptype = str(pad[2])
        if pnum:
            pad_nums.add(pnum)
        size_n = _child(pad, "size")
        w = float(size_n[1]) if size_n and len(size_n) >= 3 else 0.0
        h = float(size_n[2]) if size_n and len(size_n) >= 3 else w
        prop_n = _child(pad, "property")
        is_hs = prop_n is not None and any(str(x) == "pad_prop_heatsink" for x in prop_n[1:])
        if ptype == "thru_hole" and is_hs:
            heatsink_vias += 1
            dn = _child(pad, "drill")
            if dn and len(dn) >= 2:
                try:
                    heatsink_drill_mm = float(dn[1])
                except ValueError:
                    pass
        if ptype == "smd" and (is_hs or (w >= 1.4 and h >= 1.4)):
            area = w * h
            if area > max_ep_area:
                max_ep_area = area
                exposed_pad = {
                    "pad": pnum,
                    "size_mm": [round(w, 3), round(h, 3)],
                }

    if exposed_pad is not None and heatsink_vias > 0:
        exposed_pad["embedded_vias"] = heatsink_vias
        if heatsink_drill_mm > 0:
            exposed_pad["via_drill_mm"] = round(heatsink_drill_mm, 3)

    # Extract real embedded keep-out zones from the KiCad footprint!
    keepouts: list[dict[str, Any]] = []
    for idx, z in enumerate(_children(fp, "zone")):
        ko = _child(z, "keepout")
        if not ko:
            continue
        disallow: list[str] = []
        mapping = {
            "tracks": "tracks",
            "vias": "vias",
            "pads": "pads",
            "copperpour": "pour",
            "footprints": "footprints",
        }
        for ktag, out_name in mapping.items():
            kn = _child(ko, ktag)
            if kn and len(kn) >= 2 and str(kn[1]) == "not_allowed":
                disallow.append(out_name)
        if not disallow:
            continue
        poly_n = _child(z, "polygon")
        pts_n = _child(poly_n, "pts") if poly_n else None
        pts: list[list[float]] = []
        if pts_n:
            for xy in _children(pts_n, "xy"):
                if len(xy) >= 3:
                    pts.append([round(float(xy[1]), 4), round(float(xy[2]), 4)])
        if len(pts) < 3:
            continue
        layers_n = _child(z, "layers")
        layer_n = _child(z, "layer")
        layers_raw = [str(x) for x in layers_n[1:]] if layers_n else ([str(layer_n[1])] if layer_n and len(layer_n) >= 2 else ["*.Cu"])
        keepouts.append({
            "name": f"kicad_keepout_{idx + 1}",
            "source": f"kicad-footprints:{lib_id}",
            "layers": _classify_zone_layers(layers_raw),
            "disallow": disallow,
            "polygon_mm": pts,
        })

    out: dict[str, Any] = {
        "pad_count": len(pad_nums),
        "keepouts": keepouts,
    }
    if exposed_pad is not None:
        out["exposed_pad"] = exposed_pad
    return out


def _git_short_rev(repo: pathlib.Path) -> str:
    try:
        return subprocess.check_output(
            ["git", "-C", str(repo), "rev-parse", "--short=12", "HEAD"],
            text=True, stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        return "unknown"


# ---- Build & Validation ----

def load_yaml() -> dict[str, Any]:
    try:
        import yaml  # noqa: PLC0415
    except ImportError:
        print("PyYAML not installed: skipped", file=sys.stderr)
        raise SystemExit(77)
    return yaml.safe_load(YAML_PATH.read_text(encoding="utf-8"))


def build_library(manifest: dict[str, Any], sym_root: pathlib.Path, fp_root: pathlib.Path) -> dict[str, Any]:
    parts_out: list[dict[str, Any]] = []
    for spec in manifest["parts"]:
        sym_ref = spec["kicad_symbol"]
        sym = extract_kicad_symbol(sym_root, sym_ref)
        fp_ref = spec.get("kicad_footprint") or sym.get("footprint") or ""
        fp = extract_kicad_footprint(fp_root, fp_ref) if fp_ref else {}

        pins_sorted = [
            {"number": num, "name": info["name"], "type": info["type"]}
            for num, info in sorted(sym["pins"].items(), key=lambda kv: _natural_pin_key(kv[0]))
        ]

        # Combine real KiCad embedded footprint keep-outs with any explicit datasheet keep-outs
        keepouts = list(fp.get("keepouts", []))
        ds = spec.get("datasheet_limits") or {}
        for ko in ds.get("keepouts", []):
            keepouts.append({
                "name": str(ko["name"]),
                "source": ds.get("citation", "datasheet"),
                "layers": str(ko.get("layers", "all")),
                "disallow": [str(x) for x in ko["disallow"]],
                "polygon_mm": [[round(float(p[0]), 4), round(float(p[1]), 4)] for p in ko["polygon_mm"]],
            })

        rec: dict[str, Any] = {
            "id": str(spec["id"]),
            "category": str(spec["category"]),
            "kicad_symbol": sym_ref,
            "kicad_footprint": fp_ref,
            "datasheet_url": sym.get("datasheet", ""),
            "description": sym.get("description", ""),
            "keywords": sym.get("keywords", ""),
            "match": {
                "value": [str(x) for x in spec.get("match", {}).get("value", [])],
                "lib_id": [str(x) for x in spec.get("match", {}).get("lib_id", [])],
            },
            "pins": pins_sorted,
        }
        if fp.get("pad_count"):
            rec["pad_count"] = fp["pad_count"]
        if fp.get("exposed_pad"):
            rec["exposed_pad"] = fp["exposed_pad"]
        if keepouts:
            rec["keepouts"] = keepouts

        limits: dict[str, Any] = {}
        for key in ("citation", "supply_v_min", "supply_v_max", "max_current_a", "max_voltage_v", "thermal_vias", "rule_overrides"):
            if key in ds:
                limits[key] = ds[key]
        if limits:
            rec["datasheet_limits"] = limits

        parts_out.append(rec)

    return {
        "format": "tracemaker-part-library/1",
        "version": int(manifest.get("version", 1)),
        "sources": {
            "kicad_symbols": {
                "repo": "https://gitlab.com/kicad/libraries/kicad-symbols",
                "commit": _git_short_rev(sym_root),
            },
            "kicad_footprints": {
                "repo": "https://gitlab.com/kicad/libraries/kicad-footprints",
                "commit": _git_short_rev(fp_root),
            },
        },
        "parts": parts_out,
    }


def render_json(data: dict[str, Any]) -> str:
    return json.dumps(data, indent=1, ensure_ascii=True) + "\n"


def check(manifest: dict[str, Any]) -> int:
    errors: list[str] = []
    if not JSON_PATH.is_file():
        print(f"error: {JSON_PATH.relative_to(ROOT)} missing: run scripts/parts_library.py", file=sys.stderr)
        return 1

    raw = JSON_PATH.read_text(encoding="utf-8")
    data = json.loads(raw)
    if render_json(data) != raw:
        errors.append(f"{JSON_PATH.relative_to(ROOT)} is not canonically formatted (run scripts/parts_library.py)")

    if data.get("format") != "tracemaker-part-library/1":
        errors.append(f"unexpected format: {data.get('format')!r}")

    cat = json.loads(CATALOGUE_PATH.read_text(encoding="utf-8"))
    valid_cats = {c["id"] for c in cat["categories"]}
    valid_rules = {r["id"] for c in cat["categories"] for r in c["rules"]}

    yaml_ids = [str(p["id"]) for p in manifest["parts"]]
    json_parts = data.get("parts", [])
    json_ids = [str(p.get("id", "")) for p in json_parts]

    if len(yaml_ids) != len(set(yaml_ids)):
        errors.append("duplicate part ids in docs/part_library.yaml")
    if yaml_ids != json_ids:
        errors.append(f"part list mismatch between docs/part_library.yaml ({len(yaml_ids)}) and src/crules/parts_library.json ({len(json_ids)})")

    yaml_by_id = {str(p["id"]): p for p in manifest["parts"]}
    ko_total = 0
    pin_total = 0
    for p in json_parts:
        pid = p.get("id", "?")
        if p.get("category") not in valid_cats:
            errors.append(f"part {pid}: unknown category {p.get('category')!r}")
        if not p.get("pins"):
            errors.append(f"part {pid}: has no extracted pins")
        pin_total += len(p.get("pins", []))
        if not p.get("datasheet_url"):
            errors.append(f"part {pid}: missing datasheet_url")
        if pid in yaml_by_id:
            ym = yaml_by_id[pid]
            if p.get("category") != ym.get("category"):
                errors.append(f"part {pid}: category differs from YAML")
            if p.get("kicad_symbol") != ym.get("kicad_symbol"):
                errors.append(f"part {pid}: kicad_symbol differs from YAML")
            if p.get("match", {}).get("value") != ym.get("match", {}).get("value", []):
                errors.append(f"part {pid}: match.value differs from YAML")
            if p.get("match", {}).get("lib_id") != ym.get("match", {}).get("lib_id", []):
                errors.append(f"part {pid}: match.lib_id differs from YAML")
        for ko in p.get("keepouts", []):
            ko_total += 1
            if ko.get("layers") not in ALLOWED_LAYER_SCOPES:
                errors.append(f"part {pid}: bad keepout layers {ko.get('layers')!r}")
            dis = ko.get("disallow", [])
            if not dis or any(d not in ALLOWED_DISALLOW for d in dis):
                errors.append(f"part {pid}: bad keepout disallow {dis!r}")
            pts = ko.get("polygon_mm", [])
            if len(pts) < 3 or any(len(pt) != 2 or not all(math.isfinite(float(c)) for c in pt) for pt in pts):
                errors.append(f"part {pid}: invalid keepout polygon")
        for rid in p.get("datasheet_limits", {}).get("rule_overrides", {}):
            if rid not in valid_rules:
                errors.append(f"part {pid}: rule_override references unknown rule {rid!r}")

    for e in errors:
        print("error:", e, file=sys.stderr)
    if not errors:
        print(f"part library ok: {len(json_parts)} parts, {pin_total} pins, {ko_total} keep-outs, synced with YAML and catalogue")
    return 1 if errors else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--check", action="store_true", help="validate src/crules/parts_library.json against YAML and catalogue")
    ap.add_argument("--kicad-symbols", type=pathlib.Path, help="path to kicad-symbols git checkout")
    ap.add_argument("--kicad-footprints", type=pathlib.Path, help="path to kicad-footprints git checkout")
    a = ap.parse_args()

    manifest = load_yaml()
    if a.check:
        return check(manifest)
    if not a.kicad_symbols or not a.kicad_footprints:
        ap.error("--kicad-symbols and --kicad-footprints are required unless --check is set")
    data = build_library(manifest, a.kicad_symbols, a.kicad_footprints)
    JSON_PATH.parent.mkdir(parents=True, exist_ok=True)
    JSON_PATH.write_text(render_json(data), encoding="utf-8", newline="\n")
    print(f"wrote {JSON_PATH.relative_to(ROOT)} ({len(data['parts'])} parts)")
    return check(manifest)


if __name__ == "__main__":
    raise SystemExit(main())
