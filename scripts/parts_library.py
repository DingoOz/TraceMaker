#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Deterministically extract component data from official KiCad libraries
and merge with docs/part_library.yaml into src/crules/parts_library.json.

Usage:
  scripts/parts_library.py --kicad-symbols DIR --kicad-footprints DIR
      Extract pinouts, datasheet URLs, descriptions, embedded footprint keep-outs,
      and exposed thermal pads across all curated parts and bulk kicad_libraries
      listed in docs/part_library.yaml, writing src/crules/parts_library.json.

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

# Generic package footprint prefixes that must NEVER be auto-added as match.lib_id patterns.
GENERIC_FP_LIBS = {
    "Package_SO", "Package_QFP", "Package_DFN_QFN", "Package_BGA", "Package_LGA",
    "Package_DIP", "Package_TO_SOT_SMD", "Package_TO_SOT_THT", "Package_CSP",
    "Package_SON", "Package_LCC", "Oscillator", "Crystal",
}


# ---- Fast, deterministic S-expression parser for KiCad .kicad_sym / .kicad_mod ----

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


# ---- KiCad Symbol Extraction (.kicad_symdir / .kicad_sym) with caching ----

class KiCadExtractor:
    def __init__(self, sym_root: pathlib.Path, fp_root: pathlib.Path):
        self.sym_root = sym_root
        self.fp_root = fp_root
        self._sym_cache: dict[str, dict[str, Any]] = {}
        self._fp_cache: dict[str, dict[str, Any]] = {}

    def _find_symbol_file(self, lib: str, name: str) -> pathlib.Path | None:
        p1 = self.sym_root / f"{lib}.kicad_symdir" / f"{name}.kicad_sym"
        if p1.is_file():
            return p1
        p2 = self.sym_root / f"{lib}.kicad_sym"
        if p2.is_file():
            return p2
        return None

    def extract_symbol(self, ref: str, _depth: int = 0) -> dict[str, Any]:
        if ref in self._sym_cache:
            # Return a shallow copy of top-level dict + pins copy so callers never mutate cache
            c = self._sym_cache[ref]
            return {**c, "pins": dict(c["pins"])}
        if _depth > 8:
            raise RuntimeError(f"Cyclic (extends) chain resolving {ref}")
        lib, name = ref.split(":", 1)
        path = self._find_symbol_file(lib, name)
        if path is None:
            raise FileNotFoundError(f"KiCad symbol not found: {lib}:{name} under {self.sym_root}")
        tree = parse_sexpr(path.read_text(encoding="utf-8"))
        if not tree or not isinstance(tree[0], list):
            raise ValueError(f"Invalid S-expression in {path}")
        node = None
        for sym in _children(tree[0], "symbol"):
            if len(sym) >= 2 and sym[1] == name:
                node = sym
                break
        if node is None:
            raise KeyError(f"Symbol {name!r} not found inside {path}")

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
            base = self.extract_symbol(parent_ref, _depth + 1)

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
                base["pins"][pnum] = (pname, ptype)
            for sub in _children(n, "symbol"):
                collect_pins(sub)

        collect_pins(node)
        self._sym_cache[ref] = base
        return {**base, "pins": dict(base["pins"])}

    def extract_footprint(self, lib_id: str) -> dict[str, Any]:
        if lib_id in self._fp_cache:
            return self._fp_cache[lib_id]
        if ":" not in lib_id:
            return {}
        lib, name = lib_id.split(":", 1)
        path = self.fp_root / f"{lib}.pretty" / f"{name}.kicad_mod"
        if not path.is_file():
            self._fp_cache[lib_id] = {}
            return {}
        tree = parse_sexpr(path.read_text(encoding="utf-8"))
        if not tree or not isinstance(tree[0], list):
            self._fp_cache[lib_id] = {}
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
                    exposed_pad = {"pad": pnum, "size_mm": [round(w, 3), round(h, 3)]}

        if exposed_pad is not None and heatsink_vias > 0:
            exposed_pad["embedded_vias"] = heatsink_vias
            if heatsink_drill_mm > 0:
                exposed_pad["via_drill_mm"] = round(heatsink_drill_mm, 3)

        keepouts: list[dict[str, Any]] = []
        for idx, z in enumerate(_children(fp, "zone")):
            ko = _child(z, "keepout")
            if not ko:
                continue
            disallow: list[str] = []
            for ktag, out_name in (
                ("tracks", "tracks"), ("vias", "vias"), ("pads", "pads"),
                ("copperpour", "pour"), ("footprints", "footprints"),
            ):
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
            layers_raw = (
                [str(x) for x in layers_n[1:]] if layers_n
                else ([str(layer_n[1])] if layer_n and len(layer_n) >= 2 else ["*.Cu"])
            )
            cu = [l for l in layers_raw if l.endswith(".Cu") or l == "*.Cu"]
            if "*.Cu" in cu or len(cu) >= 4 or set(cu) == {"F.Cu", "B.Cu"}:
                lscope = "all"
            elif "F.Cu" in cu and "In1.Cu" in cu:
                lscope = "same_adjacent"
            else:
                lscope = "same"
            keepouts.append({
                "name": f"kicad_keepout_{idx + 1}",
                "source": f"kicad-footprints:{lib_id}",
                "layers": lscope,
                "disallow": disallow,
                "polygon_mm": pts,
            })

        out: dict[str, Any] = {"pad_count": len(pad_nums), "keepouts": keepouts}
        if exposed_pad is not None:
            out["exposed_pad"] = exposed_pad
        self._fp_cache[lib_id] = out
        return out


def _resolve_auto_category(cat_spec: str, sym_name: str, sym: dict[str, Any]) -> str:
    txt = f"{sym_name} {sym.get('description', '')} {sym.get('keywords', '')}".lower()
    if cat_spec == "auto_switching":
        if ("boost" in txt or "step-up" in txt or "step up" in txt) and "buck" not in txt and "step-down" not in txt:
            return "boost"
        return "buck"
    if cat_spec == "auto_protection":
        if "efuse" in txt or "e-fuse" in txt or "fuse" in txt:
            return "fuse"
        return "esd_tvs"
    if cat_spec == "auto_usb":
        if "usb 3" in txt or "usb3" in txt or "superspeed" in txt or "type-c" in txt or "pd controller" in txt:
            return "usb3_typec"
        return "usb2"
    if cat_spec == "auto_uart":
        if "rs-485" in txt or "rs485" in txt or "rs-422" in txt or "485" in sym_name.lower():
            return "rs485"
        return "rs232"
    if cat_spec == "auto_flash":
        if "qspi" in txt or "quad" in txt or "spi" in txt:
            return "qspi_flash"
        return "spi"
    if cat_spec == "auto_ram":
        if "ddr4" in txt or "lpddr4" in txt:
            return "ddr4_lpddr4"
        if "ddr3" in txt:
            return "ddr3"
        if "sdram" in txt:
            return "sdr_sdram"
        return "ic_decoupling"
    return cat_spec


def _auto_match_patterns(sym_name: str, fp_ref: str) -> dict[str, list[str]]:
    val_pats = [sym_name]
    # KiCad symbols frequently use trailing lowercase 'x' placeholders (e.g. STM32F103C8Tx -> STM32F103C8T*)
    if re.search(r"[A-Z0-9]x+$", sym_name) and len(sym_name) >= 5:
        stripped = re.sub(r"x+$", "*", sym_name)
        if stripped not in val_pats:
            val_pats.append(stripped)
    lib_pats: list[str] = []
    # Only match by footprint lib_id when the footprint is part-specific (never generic packages like SOIC-8!)
    if ":" in fp_ref:
        flib, fname = fp_ref.split(":", 1)
        if flib not in GENERIC_FP_LIBS and len(sym_name) >= 5:
            stem = sym_name.split("-")[0].lower()
            if len(stem) >= 4 and stem in fname.lower():
                lib_pats.append(f"*{fname}*")
    return {"value": val_pats, "lib_id": lib_pats}


def _git_short_rev(repo: pathlib.Path) -> str:
    try:
        return subprocess.check_output(
            ["git", "-C", str(repo), "rev-parse", "--short=12", "HEAD"],
            text=True, stderr=subprocess.DEVNULL,
        ).strip()
    except Exception:
        return "unknown"


def _make_record(
    pid: str,
    category: str,
    sym_ref: str,
    fp_ref: str,
    sym: dict[str, Any],
    fp: dict[str, Any],
    match: dict[str, list[str]],
    ds: dict[str, Any] | None = None,
) -> dict[str, Any]:
    # Compact [number, name, type] pin tuples keep multi-thousand-part libraries fast and lean.
    pins_sorted = [
        [num, info[0], info[1]]
        for num, info in sorted(sym["pins"].items(), key=lambda kv: _natural_pin_key(kv[0]))
    ]
    keepouts = list(fp.get("keepouts", []))
    ds = ds or {}
    for ko in ds.get("keepouts", []):
        keepouts.append({
            "name": str(ko["name"]),
            "source": ds.get("citation", "datasheet"),
            "layers": str(ko.get("layers", "all")),
            "disallow": [str(x) for x in ko["disallow"]],
            "polygon_mm": [[round(float(p[0]), 4), round(float(p[1]), 4)] for p in ko["polygon_mm"]],
        })

    rec: dict[str, Any] = {
        "id": pid,
        "category": category,
        "kicad_symbol": sym_ref,
        "kicad_footprint": fp_ref,
        "datasheet_url": sym.get("datasheet", ""),
        "description": sym.get("description", ""),
        "keywords": sym.get("keywords", ""),
        "match": match,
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
    return rec


def load_yaml() -> dict[str, Any]:
    try:
        import yaml  # noqa: PLC0415
    except ImportError:
        print("PyYAML not installed: skipped", file=sys.stderr)
        raise SystemExit(77)
    return yaml.safe_load(YAML_PATH.read_text(encoding="utf-8"))


def build_library(manifest: dict[str, Any], sym_root: pathlib.Path, fp_root: pathlib.Path) -> dict[str, Any]:
    ext = KiCadExtractor(sym_root, fp_root)
    parts_out: list[dict[str, Any]] = []
    seen_ids: set[str] = set()
    seen_syms: set[str] = set()

    # 1. Curated parts first (highest priority, carry verified datasheet_limits & custom match rules)
    for spec in manifest.get("parts", []):
        pid = str(spec["id"])
        sym_ref = str(spec["kicad_symbol"])
        sym = ext.extract_symbol(sym_ref)
        fp_ref = str(spec.get("kicad_footprint") or sym.get("footprint") or "")
        fp = ext.extract_footprint(fp_ref) if fp_ref else {}
        match = {
            "value": [str(x) for x in spec.get("match", {}).get("value", [])],
            "lib_id": [str(x) for x in spec.get("match", {}).get("lib_id", [])],
        }
        parts_out.append(_make_record(pid, str(spec["category"]), sym_ref, fp_ref, sym, fp, match, spec.get("datasheet_limits")))
        seen_ids.add(pid.lower())
        seen_syms.add(sym_ref)

    # 2. Bulk official KiCad libraries (deterministic alphabetical library & symbol order)
    for lib_spec in manifest.get("kicad_libraries", []):
        lib_name = str(lib_spec["library"])
        cat_spec = str(lib_spec["category"])
        sym_dir = sym_root / f"{lib_name}.kicad_symdir"
        if not sym_dir.is_dir():
            print(f"warning: KiCad symbol library directory missing: {sym_dir}", file=sys.stderr)
            continue
        for sym_file in sorted(sym_dir.glob("*.kicad_sym")):
            sym_name = sym_file.stem
            sym_ref = f"{lib_name}:{sym_name}"
            if sym_ref in seen_syms or sym_name.lower() in seen_ids:
                continue
            try:
                sym = ext.extract_symbol(sym_ref)
            except Exception as e:
                print(f"warning: skipping {sym_ref}: {e}", file=sys.stderr)
                continue
            if not sym["pins"]:
                continue
            fp_ref = str(sym.get("footprint") or "")
            fp = ext.extract_footprint(fp_ref) if fp_ref else {}
            category = _resolve_auto_category(cat_spec, sym_name, sym)
            match = _auto_match_patterns(sym_name, fp_ref)
            parts_out.append(_make_record(sym_name, category, sym_ref, fp_ref, sym, fp, match))
            seen_ids.add(sym_name.lower())
            seen_syms.add(sym_ref)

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
    """Canonical ASCII JSON: readable header + one compact JSON object per part line (fast & clean git diffs)."""
    lines = [
        "{",
        f' "format": {json.dumps(data["format"], ensure_ascii=True)},',
        f' "version": {json.dumps(data["version"], ensure_ascii=True)},',
        f' "sources": {json.dumps(data.get("sources", {}), separators=(",", ":"), ensure_ascii=True)},',
        ' "parts": [',
    ]
    parts = data.get("parts", [])
    n = len(parts)
    for i, p in enumerate(parts):
        comma = "," if i + 1 < n else ""
        lines.append("  " + json.dumps(p, separators=(",", ":"), ensure_ascii=True) + comma)
    lines.append(" ]")
    lines.append("}")
    return "\n".join(lines) + "\n"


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

    json_parts = data.get("parts", [])
    json_by_id: dict[str, dict[str, Any]] = {}
    ko_total = 0
    pin_total = 0
    for p in json_parts:
        pid = str(p.get("id", ""))
        if not pid:
            errors.append("part entry missing id")
            continue
        if pid.lower() in json_by_id:
            errors.append(f"duplicate part id {pid!r}")
        json_by_id[pid.lower()] = p
        if p.get("category") not in valid_cats:
            errors.append(f"part {pid}: unknown category {p.get('category')!r}")
        pins = p.get("pins", [])
        if not pins:
            errors.append(f"part {pid}: has no extracted pins")
        pin_total += len(pins)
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

    # Every curated part in docs/part_library.yaml must exist and match in parts_library.json
    yaml_ids = [str(p["id"]) for p in manifest.get("parts", [])]
    if len(yaml_ids) != len(set(x.lower() for x in yaml_ids)):
        errors.append("duplicate curated part ids in docs/part_library.yaml")
    for ym in manifest.get("parts", []):
        pid = str(ym["id"])
        p = json_by_id.get(pid.lower())
        if p is None:
            errors.append(f"curated part {pid} from docs/part_library.yaml missing from parts_library.json")
            continue
        if p.get("category") != ym.get("category"):
            errors.append(f"part {pid}: category differs from YAML")
        if p.get("kicad_symbol") != ym.get("kicad_symbol"):
            errors.append(f"part {pid}: kicad_symbol differs from YAML")
        if not p.get("datasheet_url"):
            errors.append(f"curated part {pid}: missing datasheet_url")

    for e in errors[:25]:
        print("error:", e, file=sys.stderr)
    if len(errors) > 25:
        print(f"... and {len(errors) - 25} more errors", file=sys.stderr)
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
