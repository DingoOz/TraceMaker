#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Terminal UI (curses) for browsing, searching, editing, validating, and extending
TraceMaker's deterministic part library (src/crules/parts_library.json).

Zero external dependencies beyond Python's standard library (curses, json).

Usage:
  python3 scripts/parts_tui.py
  python3 scripts/parts_tui.py --library path/to/my_parts.json
  python3 scripts/parts_tui.py --self-test
"""
from __future__ import annotations

import argparse
try:
    import curses
except ImportError:
    curses = None  # type: ignore[assignment]
import fnmatch
import json
import math
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parent.parent
DEFAULT_LIB = ROOT / "src" / "crules" / "parts_library.json"
DEFAULT_CAT = ROOT / "src" / "crules" / "catalogue.json"
PROMPT_DOC = ROOT / "docs" / "how-to" / "part-library.md"

ALLOWED_LAYERS = ("all", "same", "adjacent", "same_adjacent")
ALLOWED_DISALLOW = ("tracks", "vias", "pads", "pour", "footprints")


# ==================== Pure Data Store & Validation (Headless-Testable) ====================

class PartLibraryStore:
    def __init__(self, lib_path: pathlib.Path, cat_path: pathlib.Path = DEFAULT_CAT):
        self.lib_path = lib_path
        self.cat_path = cat_path
        self.valid_categories: list[str] = []
        self.valid_rules: set[str] = set()
        self.data: dict[str, Any] = {}
        self.dirty = False
        self._load_catalogue()
        self.load()

    def _load_catalogue(self) -> None:
        if self.cat_path.is_file():
            cat = json.loads(self.cat_path.read_text(encoding="utf-8"))
            self.valid_categories = [c["id"] for c in cat.get("categories", [])]
            self.valid_rules = {r["id"] for c in cat.get("categories", []) for r in c.get("rules", [])}

    def load(self) -> None:
        if self.lib_path.is_file():
            self.data = json.loads(self.lib_path.read_text(encoding="utf-8"))
        else:
            self.data = {"format": "tracemaker-part-library/1", "version": 1, "parts": []}
        self.dirty = False

    @property
    def parts(self) -> list[dict[str, Any]]:
        return self.data.setdefault("parts", [])

    def categories_present(self) -> list[str]:
        seen: list[str] = []
        for p in self.parts:
            c = str(p.get("category", ""))
            if c and c not in seen:
                seen.append(c)
        return seen

    def filtered_indices(self, query: str = "", category: str = "") -> list[int]:
        q = query.strip().lower()
        out: list[int] = []
        for i, p in enumerate(self.parts):
            if category and p.get("category") != category:
                continue
            if q:
                hay = " ".join([
                    str(p.get("id", "")),
                    str(p.get("category", "")),
                    str(p.get("description", "")),
                    str(p.get("kicad_symbol", "")),
                    str(p.get("kicad_footprint", "")),
                    " ".join(p.get("match", {}).get("value", [])),
                    " ".join(p.get("match", {}).get("lib_id", [])),
                ]).lower()
                if q not in hay:
                    continue
            out.append(i)
        return out

    def validate_part(self, p: dict[str, Any]) -> list[str]:
        errs: list[str] = []
        pid = str(p.get("id", "")).strip()
        if not pid:
            errs.append("missing non-empty 'id'")
        cat = str(p.get("category", "")).strip()
        if not cat:
            errs.append(f"{pid or '?'}: missing 'category'")
        elif self.valid_categories and cat not in self.valid_categories:
            errs.append(f"{pid}: unknown category '{cat}'")
        pins = p.get("pins", [])
        if not isinstance(pins, list):
            errs.append(f"{pid}: 'pins' must be a list")
        else:
            for idx, pin in enumerate(pins):
                if isinstance(pin, list):
                    if len(pin) < 2 or not str(pin[0]).strip():
                        errs.append(f"{pid}: pin[{idx}] invalid [number, name, type] tuple")
                elif isinstance(pin, dict):
                    if not str(pin.get("number", "")).strip():
                        errs.append(f"{pid}: pin[{idx}] missing 'number'")
                else:
                    errs.append(f"{pid}: pin[{idx}] must be object or [number, name, type] list")
        for ko in p.get("keepouts", []):
            if ko.get("layers") not in ALLOWED_LAYERS:
                errs.append(f"{pid}: keepout '{ko.get('name', '?')}' bad layers '{ko.get('layers')}'")
            dis = ko.get("disallow", [])
            if not dis or any(d not in ALLOWED_DISALLOW for d in dis):
                errs.append(f"{pid}: keepout '{ko.get('name', '?')}' bad disallow {dis!r}")
            pts = ko.get("polygon_mm", [])
            if not isinstance(pts, list) or len(pts) < 3:
                errs.append(f"{pid}: keepout '{ko.get('name', '?')}' needs >= 3 polygon points")
            else:
                for pt in pts:
                    if not isinstance(pt, list) or len(pt) != 2 or not all(isinstance(v, (int, float)) and math.isfinite(v) for v in pt):
                        errs.append(f"{pid}: keepout '{ko.get('name', '?')}' invalid point {pt!r}")
                        break
        for rid in p.get("datasheet_limits", {}).get("rule_overrides", {}):
            if self.valid_rules and rid not in self.valid_rules:
                errs.append(f"{pid}: unknown rule_override '{rid}'")
        return errs

    def validate_all(self) -> list[str]:
        errs: list[str] = []
        if self.data.get("format") != "tracemaker-part-library/1":
            errs.append(f"bad format '{self.data.get('format')}' (expected 'tracemaker-part-library/1')")
        ids: set[str] = set()
        for p in self.parts:
            pid = str(p.get("id", ""))
            if pid in ids:
                errs.append(f"duplicate part id '{pid}'")
            ids.add(pid)
            errs.extend(self.validate_part(p))
        return errs

    def upsert_part(self, part: dict[str, Any]) -> str:
        errs = self.validate_part(part)
        if errs:
            raise ValueError("; ".join(errs))
        pid = part["id"]
        for i, existing in enumerate(self.parts):
            if existing.get("id") == pid:
                self.parts[i] = part
                self.dirty = True
                return "updated"
        self.parts.append(part)
        self.dirty = True
        return "added"

    def delete_index(self, idx: int) -> str:
        removed = self.parts.pop(idx)
        self.dirty = True
        return str(removed.get("id", "?"))

    def import_json_file(self, path: pathlib.Path) -> tuple[int, int]:
        raw = json.loads(path.read_text(encoding="utf-8"))
        incoming: list[dict[str, Any]]
        if isinstance(raw, dict) and "parts" in raw and isinstance(raw["parts"], list):
            incoming = raw["parts"]
        elif isinstance(raw, dict) and "id" in raw:
            incoming = [raw]
        elif isinstance(raw, list):
            incoming = raw
        else:
            raise ValueError("JSON must be a tracemaker-part-library/1 object, a part object, or a list of parts")
        added = updated = 0
        for p in incoming:
            if not isinstance(p, dict):
                raise ValueError("each part entry must be a JSON object")
            res = self.upsert_part(p)
            if res == "added":
                added += 1
            else:
                updated += 1
        return added, updated

    def save(self) -> None:
        errs = self.validate_all()
        if errs:
            raise ValueError("cannot save invalid library: " + "; ".join(errs[:3]))
        self.lib_path.parent.mkdir(parents=True, exist_ok=True)
        lines = [
            "{",
            f' "format": {json.dumps(self.data["format"], ensure_ascii=True)},',
            f' "version": {json.dumps(self.data["version"], ensure_ascii=True)},',
            f' "sources": {json.dumps(self.data.get("sources", {}), separators=(",", ":"), ensure_ascii=True)},',
            ' "parts": [',
        ]
        n = len(self.parts)
        for i, p in enumerate(self.parts):
            comma = "," if i + 1 < n else ""
            lines.append("  " + json.dumps(p, separators=(",", ":"), ensure_ascii=True) + comma)
        lines.append(" ]")
        lines.append("}")
        self.lib_path.write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
        self.dirty = False

    def match_kicad_pcb(self, board_path: pathlib.Path) -> list[str]:
        txt = board_path.read_text(encoding="utf-8", errors="ignore")
        # Extract (footprint "lib_id" ... (property "Reference" "...") (property "Value" "...") ...)
        fp_re = re.compile(r'\((?:footprint|module)\s+"?([^"\s)]+)"?', re.M)
        starts = [m.start() for m in fp_re.finditer(txt)]
        starts.append(len(txt))
        hits: list[tuple[str, str, str, str]] = []
        for a, b in zip(starts, starts[1:]):
            chunk = txt[a:b]
            m_lib = fp_re.match(chunk)
            lib_id = m_lib.group(1) if m_lib else ""
            m_ref = re.search(r'\((?:property|fp_text)\s+"?(?:Reference|reference)"?\s+"([^"]+)"', chunk)
            m_val = re.search(r'\((?:property|fp_text)\s+"?(?:Value|value)"?\s+"([^"]+)"', chunk)
            ref = m_ref.group(1) if m_ref else "?"
            val = m_val.group(1) if m_val else ""
            val_lo, lib_lo = val.lower(), lib_id.lower()
            best_part = None
            best_score = -1
            best_how = ""
            for p in self.parts:
                id_lo = str(p.get("id", "")).lower()
                sc = -1
                how = ""
                if val_lo and val_lo == id_lo:
                    sc, how = 2500 + len(id_lo), f"value:{p['id']}"
                for pat in p.get("match", {}).get("value", []):
                    if val_lo and fnmatch.fnmatchcase(val_lo, pat.lower()):
                        s2 = 2000 + sum(1 for c in pat if c not in "*?")
                        if s2 > sc:
                            sc, how = s2, f"value:{pat}"
                for pat in p.get("match", {}).get("lib_id", []):
                    if lib_lo and fnmatch.fnmatchcase(lib_lo, pat.lower()):
                        s2 = 1000 + sum(1 for c in pat if c not in "*?")
                        if s2 > sc:
                            sc, how = s2, f"lib_id:{pat}"
                if sc > best_score:
                    best_score, best_part, best_how = sc, p, how
            if best_part is not None:
                hits.append((ref, val, str(best_part["id"]), f"[{best_part.get('category')}, {best_how}]"))
        hits.sort(key=lambda x: [int(t) if t.isdigit() else t.lower() for t in re.split(r"(\d+)", x[0])])
        if not hits:
            return [f"No part library matches in {board_path.name} (scanned {max(0, len(starts)-1)} footprints)."]
        lines = [f"Matched {len(hits)} footprint(s) in {board_path.name}:", ""]
        for ref, val, pid, meta in hits:
            lines.append(f"  {ref:<8} ({val}) -> {pid} {meta}")
        return lines

    def format_detail_lines(self, p: dict[str, Any]) -> list[tuple[str, str]]:
        """Returns (style, text) lines for the right detail pane."""
        lines: list[tuple[str, str]] = []
        lines.append(("title", f"{p.get('id', '?')}   [{p.get('category', '?')}]"))
        if p.get("description"):
            lines.append(("text", f"  {p['description']}"))
        lines.append(("text", ""))

        lines.append(("section", "KiCad & Sources"))
        lines.append(("kv", f"  Symbol:     {p.get('kicad_symbol') or '(none)'}"))
        lines.append(("kv", f"  Footprint:  {p.get('kicad_footprint') or '(none)'}"))
        lines.append(("kv", f"  Datasheet:  {p.get('datasheet_url') or '(none)'}"))
        mv = ", ".join(p.get("match", {}).get("value", [])) or "(none)"
        ml = ", ".join(p.get("match", {}).get("lib_id", [])) or "(none)"
        lines.append(("kv", f"  Match val:  {mv}"))
        lines.append(("kv", f"  Match lib:  {ml}"))
        lines.append(("text", ""))

        dl = p.get("datasheet_limits") or {}
        if dl:
            lines.append(("section", "Datasheet Limits"))
            if dl.get("citation"):
                lines.append(("kv", f"  Citation:   {dl['citation']}"))
            if "supply_v_min" in dl or "supply_v_max" in dl:
                lines.append(("kv", f"  Supply V:   {dl.get('supply_v_min', '?')} .. {dl.get('supply_v_max', '?')} V"))
            if "max_current_a" in dl:
                lines.append(("kv", f"  Max I:      {dl['max_current_a']} A"))
            if "max_voltage_v" in dl:
                lines.append(("kv", f"  Max V:      {dl['max_voltage_v']} V"))
            tv = dl.get("thermal_vias")
            if isinstance(tv, dict):
                lines.append(("kv", f"  Therm vias: >= {tv.get('count_min', '?')} @ {tv.get('drill_mm', '?')}mm drill, {tv.get('pitch_mm', '?')}mm pitch"))
            for rid, params in (dl.get("rule_overrides") or {}).items():
                lines.append(("accent", f"  Override {rid}: {json.dumps(params)}"))
            lines.append(("text", ""))

        ep = p.get("exposed_pad")
        if isinstance(ep, dict):
            lines.append(("section", "Exposed Thermal Pad"))
            sz = ep.get("size_mm", [0, 0])
            extra = f", {ep['embedded_vias']} embedded vias @ {ep.get('via_drill_mm', '?')}mm" if ep.get("embedded_vias") else ""
            lines.append(("kv", f"  Pad {ep.get('pad', '?')}: {sz[0]} x {sz[1]} mm{extra}"))
            lines.append(("text", ""))

        kos = p.get("keepouts") or []
        if kos:
            lines.append(("section", f"Keep-out Polygons ({len(kos)})"))
            for ko in kos:
                dis = " ".join(ko.get("disallow", []))
                lines.append(("warn", f"  {ko.get('name', 'keepout')}  layers={ko.get('layers')}  disallow=[{dis}]"))
                if ko.get("source"):
                    lines.append(("muted", f"    source: {ko['source']}"))
                pts = "  ".join(f"({x},{y})" for x, y in ko.get("polygon_mm", []))
                lines.append(("muted", f"    pts(mm): {pts}"))
            lines.append(("text", ""))

        pins = p.get("pins") or []
        lines.append(("section", f"Pinout ({len(pins)} pins)"))
        for pin in pins:
            if isinstance(pin, list):
                pnum = str(pin[0]) if len(pin) > 0 else ""
                pnam = str(pin[1]) if len(pin) > 1 and pin[1] else "~"
                ptyp = str(pin[2]) if len(pin) > 2 else ""
            else:
                pnum = str(pin.get("number", ""))
                pnam = str(pin.get("name") or "~")
                ptyp = str(pin.get("type", ""))
            lines.append(("pin", f"  {pnum:<6} {pnam:<22} {ptyp}"))
        return lines


def extract_ai_prompt_text() -> str:
    if PROMPT_DOC.is_file():
        txt = PROMPT_DOC.read_text(encoding="utf-8")
        m = re.search(r"````markdown\n(.*?)\n````", txt, re.S)
        if m:
            return m.group(1).strip() + "\n"
    return (
        "Extract a tracemaker-part-library/1 JSON record from the attached datasheet. "
        "Cite exact datasheet pages/sections, never invent missing limits, and use KiCad footprint-local mm (y-down).\n"
    )


def copy_to_clipboard(text: str) -> str | None:
    for cmd in (["wl-copy"], ["xclip", "-selection", "clipboard"], ["xsel", "--clipboard", "--input"], ["pbcopy"]):
        if shutil.which(cmd[0]):
            try:
                subprocess.run(cmd, input=text, text=True, check=True, timeout=3)
                return cmd[0]
            except Exception:
                continue
    return None


# ==================== Curses TUI ====================

class PartsTUI:
    def __init__(self, stdscr: Any, store: PartLibraryStore):
        self.scr = stdscr
        self.store = store
        self.query = ""
        self.cat_filter = ""
        self.sel = 0
        self.list_scroll = 0
        self.detail_scroll = 0
        self.focus = "list"  # "list" or "detail"
        self.status = "Ready — press ? for help, / to search, a to add, i to import JSON, v to validate, s to save"
        self.use_color = False
        self._init_colors()

    def _init_colors(self) -> None:
        try:
            curses.curs_set(0)
        except curses.error:
            pass
        self.scr.keypad(True)
        if curses.has_colors():
            curses.start_color()
            curses.use_default_colors()
            curses.init_pair(1, curses.COLOR_BLACK, curses.COLOR_CYAN)    # header / active bar
            curses.init_pair(2, curses.COLOR_CYAN, -1)                    # section headers
            curses.init_pair(3, curses.COLOR_YELLOW, -1)                  # warnings / keepouts / badges
            curses.init_pair(4, curses.COLOR_GREEN, -1)                   # accents / OK
            curses.init_pair(5, curses.COLOR_BLACK, curses.COLOR_WHITE)   # selected row
            curses.init_pair(6, curses.COLOR_RED, -1)                     # errors / modified
            curses.init_pair(7, curses.COLOR_MAGENTA, -1)                 # title
            self.use_color = True

    def attr(self, pair: int, extra: int = 0) -> int:
        return (curses.color_pair(pair) if self.use_color else 0) | extra

    def addn(self, y: int, x: int, s: str, maxw: int, a: int = 0) -> None:
        if maxw <= 0 or y < 0 or x < 0:
            return
        try:
            self.scr.addnstr(y, x, s, maxw, a)
        except curses.error:
            pass

    def prompt_line(self, label: str, initial: str = "") -> str | None:
        h, w = self.scr.getmaxyx()
        y = h - 1
        buf = list(initial)
        pos = len(buf)
        try:
            curses.curs_set(1)
        except curses.error:
            pass
        while True:
            self.scr.move(y, 0)
            self.scr.clrtoeol()
            prefix = f"{label}: "
            self.addn(y, 0, prefix, w - 1, self.attr(1, curses.A_BOLD))
            avail = max(1, w - len(prefix) - 1)
            txt = "".join(buf)
            start = max(0, pos - avail + 1)
            self.addn(y, len(prefix), txt[start:start + avail], avail)
            try:
                self.scr.move(y, min(w - 1, len(prefix) + pos - start))
            except curses.error:
                pass
            self.scr.refresh()
            ch = self.scr.getch()
            if ch in (27,):  # ESC
                res = None
                break
            if ch in (10, 13, curses.KEY_ENTER):
                res = "".join(buf)
                break
            if ch in (curses.KEY_BACKSPACE, 127, 8):
                if pos > 0:
                    buf.pop(pos - 1)
                    pos -= 1
            elif ch == curses.KEY_DC:
                if pos < len(buf):
                    buf.pop(pos)
            elif ch == curses.KEY_LEFT:
                pos = max(0, pos - 1)
            elif ch == curses.KEY_RIGHT:
                pos = min(len(buf), pos + 1)
            elif ch == curses.KEY_HOME:
                pos = 0
            elif ch == curses.KEY_END:
                pos = len(buf)
            elif 32 <= ch <= 126:
                buf.insert(pos, chr(ch))
                pos += 1
        try:
            curses.curs_set(0)
        except curses.error:
            pass
        return res

    def show_popup(self, title: str, lines: list[str]) -> None:
        scroll = 0
        while True:
            h, w = self.scr.getmaxyx()
            bh = min(h - 4, max(8, len(lines) + 4))
            bw = min(w - 6, max(52, min(104, max((len(l) for l in lines), default=40) + 6)))
            y0 = max(1, (h - bh) // 2)
            x0 = max(2, (w - bw) // 2)
            win = curses.newwin(bh, bw, y0, x0)
            win.keypad(True)
            win.box()
            try:
                win.addnstr(0, 2, f" {title} ", bw - 4, self.attr(2, curses.A_BOLD))
            except curses.error:
                pass
            inner_h = bh - 3
            max_scroll = max(0, len(lines) - inner_h)
            scroll = max(0, min(scroll, max_scroll))
            for row in range(inner_h):
                idx = scroll + row
                if idx < len(lines):
                    try:
                        win.addnstr(1 + row, 2, lines[idx], bw - 4)
                    except curses.error:
                        pass
            foot = " Up/Down/PgUp/PgDn scroll | Any other key closes "
            try:
                win.addnstr(bh - 1, max(2, (bw - len(foot)) // 2), foot, bw - 4, self.attr(1))
            except curses.error:
                pass
            win.refresh()
            ch = win.getch()
            if ch in (curses.KEY_DOWN, ord("j")):
                scroll = min(max_scroll, scroll + 1)
            elif ch in (curses.KEY_UP, ord("k")):
                scroll = max(0, scroll - 1)
            elif ch == curses.KEY_NPAGE:
                scroll = min(max_scroll, scroll + inner_h)
            elif ch == curses.KEY_PPAGE:
                scroll = max(0, scroll - inner_h)
            else:
                break

    def edit_part_in_editor(self, part: dict[str, Any], is_new: bool = False) -> None:
        editor = os.environ.get("VISUAL") or os.environ.get("EDITOR") or ("nano" if shutil.which("nano") else "vi")
        with tempfile.NamedTemporaryFile("w", suffix=".json", delete=False, encoding="utf-8") as tf:
            json.dump(part, tf, indent=2, ensure_ascii=True)
            tf.write("\n")
            tmp = pathlib.Path(tf.name)
        try:
            curses.def_prog_mode()
            curses.endwin()
            subprocess.run([editor, str(tmp)], check=False)
            curses.reset_prog_mode()
            self.scr.refresh()
            edited = json.loads(tmp.read_text(encoding="utf-8"))
            res = self.store.upsert_part(edited)
            self.status = f"{res.capitalize()} part '{edited['id']}' (unsaved — press s to save)"
        except Exception as e:
            self.show_popup("Edit Error (changes discarded)", [str(e)])
            self.status = f"Edit failed: {e}"
        finally:
            tmp.unlink(missing_ok=True)
            try:
                curses.curs_set(0)
            except curses.error:
                pass

    def guided_add_part(self) -> None:
        pid = self.prompt_line("New part ID (e.g. STM32G031F8P6)")
        if not pid or not pid.strip():
            self.status = "Add cancelled"
            return
        pid = pid.strip()
        cats_hint = ", ".join(self.store.valid_categories[:8]) + ", ..."
        cat = self.prompt_line(f"Category ({cats_hint})", "ic_decoupling")
        if not cat:
            self.status = "Add cancelled"
            return
        cat = cat.strip()
        if self.store.valid_categories and cat not in self.store.valid_categories:
            self.show_popup("Unknown Category", [f"'{cat}' is not in catalogue.json.", "", "Valid categories:"] + [", ".join(self.store.valid_categories[i:i+6]) for i in range(0, len(self.store.valid_categories), 6)])
            return
        ds = self.prompt_line("Datasheet URL", "https://")
        if ds is None:
            return
        desc = self.prompt_line("Short description", "")
        if desc is None:
            return
        val_pat = self.prompt_line("Value match wildcard(s), comma-separated", f"{pid}*")
        if val_pat is None:
            return
        cite = self.prompt_line("Datasheet citation (doc/rev/section)", f"{pid} Datasheet")
        if cite is None:
            return
        imax_s = self.prompt_line("Max current in A (leave blank to omit)", "")
        if imax_s is None:
            return
        part: dict[str, Any] = {
            "id": pid,
            "category": cat,
            "kicad_symbol": "",
            "kicad_footprint": "",
            "datasheet_url": ds.strip(),
            "description": desc.strip(),
            "keywords": "",
            "match": {
                "value": [x.strip() for x in val_pat.split(",") if x.strip()],
                "lib_id": [],
            },
            "pins": [],
        }
        dl: dict[str, Any] = {}
        if cite.strip():
            dl["citation"] = cite.strip()
        if imax_s.strip():
            try:
                dl["max_current_a"] = float(imax_s.strip())
            except ValueError:
                self.status = f"Invalid current '{imax_s}'"
                return
        if dl:
            part["datasheet_limits"] = dl
        try:
            res = self.store.upsert_part(part)
            self.status = f"{res.capitalize()} '{pid}' — press e to edit full JSON/pins, s to save"
        except Exception as e:
            self.show_popup("Validation Error", [str(e)])

    def draw(self, indices: list[int]) -> None:
        self.scr.erase()
        h, w = self.scr.getmaxyx()
        if h < 10 or w < 50:
            self.addn(0, 0, "Terminal too small (need >= 50x10)", max(1, w - 1))
            self.scr.refresh()
            return

        # 1. Top Header Bar
        total_pins = sum(len(p.get("pins", [])) for p in self.store.parts)
        total_ko = sum(len(p.get("keepouts", [])) for p in self.store.parts)
        mod = " *MODIFIED*" if self.store.dirty else ""
        hdr = f" TraceMaker Part Library TUI | {self.store.lib_path.name}{mod} | {len(self.store.parts)} parts, {total_pins} pins, {total_ko} keepouts "
        self.addn(0, 0, hdr.ljust(w), w, self.attr(1, curses.A_BOLD))

        # 2. Filter Status Line
        filt = f" Filter: /{self.query or '*'}  |  Category: {self.cat_filter or 'ALL'}  |  Showing {len(indices)}/{len(self.store.parts)}  |  Focus: {self.focus.upper()} (Tab)"
        self.addn(1, 0, filt, w - 1, self.attr(2))

        # 3. Split Panes
        left_w = max(32, min(48, w * 40 // 100))
        right_x = left_w + 1
        right_w = max(10, w - right_x - 1)
        body_y = 2
        body_h = h - 4

        # Vertical divider
        for y in range(body_y, body_y + body_h):
            try:
                self.scr.addch(y, left_w, curses.ACS_VLINE, self.attr(2))
            except curses.error:
                pass

        # Clamp selection & list scroll
        if indices:
            self.sel = max(0, min(self.sel, len(indices) - 1))
            if self.sel < self.list_scroll:
                self.list_scroll = self.sel
            elif self.sel >= self.list_scroll + body_h:
                self.list_scroll = self.sel - body_h + 1
        else:
            self.sel = 0
            self.list_scroll = 0

        # Draw left pane (part list)
        for row in range(body_h):
            li = self.list_scroll + row
            if li >= len(indices):
                break
            p = self.store.parts[indices[li]]
            is_sel = (li == self.sel)
            badges = ""
            if p.get("keepouts"):
                badges += " KO"
            if p.get("exposed_pad"):
                badges += " EP"
            label = f" {str(p.get('id', '')):<22.22} {str(p.get('category', '')):<11.11}{badges}"
            a = self.attr(5, curses.A_BOLD) if is_sel else (self.attr(3) if p.get("keepouts") else 0)
            self.addn(body_y + row, 0, label.ljust(left_w), left_w, a)

        # Draw right pane (part detail)
        if indices:
            cur_part = self.store.parts[indices[self.sel]]
            dlines = self.store.format_detail_lines(cur_part)
            max_ds = max(0, len(dlines) - body_h)
            self.detail_scroll = max(0, min(self.detail_scroll, max_ds))
            for row in range(body_h):
                di = self.detail_scroll + row
                if di >= len(dlines):
                    break
                st, txt = dlines[di]
                if st == "title":
                    a = self.attr(7, curses.A_BOLD)
                elif st == "section":
                    a = self.attr(2, curses.A_BOLD)
                elif st == "warn":
                    a = self.attr(3, curses.A_BOLD)
                elif st == "accent":
                    a = self.attr(4, curses.A_BOLD)
                elif st == "muted":
                    a = curses.A_DIM
                else:
                    a = 0
                self.addn(body_y + row, right_x + 1, txt, right_w, a)
        else:
            self.addn(body_y + 1, right_x + 2, "(No parts match the current filter)", right_w, self.attr(3))

        # 4. Hotkey Bar + Status Line
        keys = " /Search  f:Cat  Tab:Pane  a:Add  e:Edit($EDITOR)  i:ImportJSON  d:Del  m:MatchPCB  v:Validate  p:AIPrompt  s:Save  ?:Help  q:Quit "
        self.addn(h - 2, 0, keys.ljust(w), w, self.attr(1))
        st_a = self.attr(6, curses.A_BOLD) if "error" in self.status.lower() or "fail" in self.status.lower() else self.attr(4)
        self.addn(h - 1, 0, f" {self.status}", w - 1, st_a)
        self.scr.refresh()

    def run(self) -> int:
        while True:
            indices = self.store.filtered_indices(self.query, self.cat_filter)
            self.draw(indices)
            ch = self.scr.getch()
            h, _ = self.scr.getmaxyx()
            page = max(1, h - 6)

            if ch == ord("q"):
                if self.store.dirty:
                    ans = self.prompt_line("Unsaved changes! Type 'y' to quit without saving (or 's' to save & quit)")
                    if ans and ans.strip().lower() == "s":
                        try:
                            self.store.save()
                            return 0
                        except Exception as e:
                            self.show_popup("Save Failed", [str(e)])
                            continue
                    if not ans or ans.strip().lower() != "y":
                        self.status = "Quit cancelled"
                        continue
                return 0
            elif ch == 9:  # Tab
                self.focus = "detail" if self.focus == "list" else "list"
            elif ch in (curses.KEY_DOWN, ord("j")):
                if self.focus == "list" and indices:
                    self.sel = min(len(indices) - 1, self.sel + 1)
                    self.detail_scroll = 0
                else:
                    self.detail_scroll += 1
            elif ch in (curses.KEY_UP, ord("k")):
                if self.focus == "list" and indices:
                    self.sel = max(0, self.sel - 1)
                    self.detail_scroll = 0
                else:
                    self.detail_scroll = max(0, self.detail_scroll - 1)
            elif ch == curses.KEY_NPAGE:
                if self.focus == "list" and indices:
                    self.sel = min(len(indices) - 1, self.sel + page)
                    self.detail_scroll = 0
                else:
                    self.detail_scroll += page
            elif ch == curses.KEY_PPAGE:
                if self.focus == "list" and indices:
                    self.sel = max(0, self.sel - page)
                    self.detail_scroll = 0
                else:
                    self.detail_scroll = max(0, self.detail_scroll - page)
            elif ch == ord("/"):
                q = self.prompt_line("Search (empty clears)", self.query)
                if q is not None:
                    self.query = q
                    self.sel = 0
                    self.detail_scroll = 0
                    self.status = f"Search filter: '{self.query}'" if self.query else "Cleared search filter"
            elif ch == ord("f"):
                cats = [""] + self.store.categories_present()
                cur = cats.index(self.cat_filter) if self.cat_filter in cats else 0
                self.cat_filter = cats[(cur + 1) % len(cats)]
                self.sel = 0
                self.detail_scroll = 0
                self.status = f"Category filter: {self.cat_filter or 'ALL'}"
            elif ch == ord("a"):
                self.guided_add_part()
            elif ch == ord("e") and indices:
                p = json.loads(json.dumps(self.store.parts[indices[self.sel]]))
                self.edit_part_in_editor(p)
            elif ch == ord("d") and indices:
                pid = self.store.parts[indices[self.sel]].get("id", "?")
                ans = self.prompt_line(f"Delete '{pid}'? Type 'yes' to confirm")
                if ans and ans.strip().lower() == "yes":
                    self.store.delete_index(indices[self.sel])
                    self.status = f"Deleted '{pid}' (unsaved — press s to save)"
                else:
                    self.status = "Delete cancelled"
            elif ch == ord("i"):
                pstr = self.prompt_line("Import JSON file path (AI draft or custom library)")
                if pstr:
                    try:
                        added, updated = self.store.import_json_file(pathlib.Path(pstr.strip()).expanduser())
                        self.status = f"Imported {added} new, {updated} updated part(s) (press s to save)"
                    except Exception as e:
                        self.show_popup("Import Error", [str(e)])
                        self.status = f"Import failed: {e}"
            elif ch == ord("v"):
                errs = self.store.validate_all()
                if not errs:
                    self.show_popup("Validation OK", [f"All {len(self.store.parts)} parts passed strict schema and catalogue checks!"])
                    self.status = "Validation passed (0 errors)"
                else:
                    self.show_popup(f"Validation Failed ({len(errs)} errors)", errs)
                    self.status = f"Validation failed: {len(errs)} error(s)"
            elif ch == ord("m"):
                bstr = self.prompt_line("Path to .kicad_pcb board to test-match")
                if bstr:
                    bp = pathlib.Path(bstr.strip()).expanduser()
                    if not bp.is_file():
                        self.status = f"Board file not found: {bp}"
                    else:
                        lines = self.store.match_kicad_pcb(bp)
                        self.show_popup(f"Board Matches: {bp.name}", lines)
            elif ch == ord("p"):
                prompt = extract_ai_prompt_text()
                tool = copy_to_clipboard(prompt)
                out = pathlib.Path.cwd() / "tracemaker_part_prompt.txt"
                out.write_text(prompt, encoding="utf-8")
                msg = [
                    f"Saved AI datasheet-extraction prompt to: {out}",
                    f"Clipboard: copied via {tool}" if tool else "Clipboard: no clipboard tool found (open the saved file above)",
                    "",
                    "Workflow:",
                    "  1. Attach your component's official PDF datasheet to your AI.",
                    "  2. Paste the prompt and save the JSON output as my_part.json.",
                    "  3. Review every cited datasheet page/figure.",
                    "  4. Press 'i' in this TUI to import & validate my_part.json, then 's' to save!",
                ]
                self.show_popup("AI Datasheet Extraction Prompt", msg)
                self.status = f"Prompt exported to {out.name}"
            elif ch == ord("s"):
                try:
                    self.store.save()
                    self.status = f"Saved {len(self.store.parts)} parts to {self.store.lib_path}"
                except Exception as e:
                    self.show_popup("Save Error", [str(e)])
                    self.status = f"Save failed: {e}"
            elif ch == ord("?"):
                self.show_popup("TraceMaker Part Library TUI — Help", [
                    "Navigation:",
                    "  Up/Down or j/k    Move selection (or scroll detail when Detail pane focused)",
                    "  PgUp / PgDn       Scroll by page",
                    "  Tab               Toggle focus between Part List and Detail/Pinout pane",
                    "  /                 Search parts by ID, category, description, or match pattern",
                    "  f                 Cycle category filter",
                    "",
                    "Library Management:",
                    "  a                 Add a new part (guided prompt)",
                    "  e                 Edit selected part's full JSON in $EDITOR (validated on save)",
                    "  i                 Import & merge parts from a JSON file (e.g. AI-extracted draft)",
                    "  d                 Delete selected part",
                    "  v                 Run strict schema + catalogue validation on all parts",
                    "  m                 Test-match the library against a .kicad_pcb board",
                    "  p                 Export/copy the AI PDF-datasheet extraction prompt",
                    "  s                 Save canonical JSON to disk",
                    "  q                 Quit (prompts if unsaved changes exist)",
                ])


def self_test(lib_path: pathlib.Path) -> int:
    store = PartLibraryStore(lib_path)
    errs = store.validate_all()
    if errs:
        for e in errs:
            print("error:", e, file=sys.stderr)
        return 1
    assert len(store.parts) >= 40, f"expected >=40 parts, got {len(store.parts)}"
    esp_idx = store.filtered_indices("esp32-wroom-32", "rf_module")
    assert esp_idx, "expected ESP32-WROOM-32 in filtered results"
    lines = store.format_detail_lines(store.parts[esp_idx[0]])
    assert any("Pinout" in txt for _, txt in lines)
    # Test upsert + import + delete on an in-memory copy
    sample = {
        "id": "TEST-PART-1",
        "category": "ldo",
        "kicad_symbol": "",
        "kicad_footprint": "",
        "datasheet_url": "https://example.invalid/test.pdf",
        "description": "Self-test LDO",
        "keywords": "",
        "match": {"value": ["TEST-PART-1*"], "lib_id": []},
        "pins": [{"number": "1", "name": "GND", "type": "power_in"}],
    }
    assert store.upsert_part(sample) == "added"
    assert store.upsert_part(sample) == "updated"
    assert not store.validate_all()
    store.delete_index(len(store.parts) - 1)
    assert extract_ai_prompt_text().strip()
    print(f"parts_tui self-test ok: {len(store.parts)} parts, {len(store.categories_present())} categories, {len(lines)} detail lines")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--library", type=pathlib.Path, default=DEFAULT_LIB, help="Part library JSON file to manage")
    ap.add_argument("--self-test", action="store_true", help="Run headless validation/store self-test and exit")
    args = ap.parse_args()

    if args.self_test:
        return self_test(args.library)

    if curses is None:
        print("error: Python 'curses' module is not available (on Windows, install 'windows-curses')", file=sys.stderr)
        return 1

    store = PartLibraryStore(args.library)
    return curses.wrapper(lambda scr: PartsTUI(scr, store).run())


if __name__ == "__main__":
    raise SystemExit(main())
