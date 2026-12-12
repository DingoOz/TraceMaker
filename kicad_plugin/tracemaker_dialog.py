# SPDX-License-Identifier: GPL-3.0-or-later
"""KiCad 10 IPC action plugin: edit per-project TraceMaker settings (`tracemaker.json`) in a GUI dialog."""
from __future__ import annotations

import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import tracemaker_settings  # noqa: E402


def _refill_to_str(v) -> str:
    if v is True:
        return "true"
    if v is False:
        return "false"
    return "auto"


def _str_to_refill(s: str):
    if s == "true":
        return True
    if s == "false":
        return False
    return "auto"


def edit_settings_dialog(initial: dict, project_dir: str) -> dict | None:
    """Shows a Tk dialog to edit `tracemaker.json` settings. Returns validated dict on Save, or None on Cancel."""
    try:
        import tkinter as tk
        from tkinter import messagebox, ttk
    except ImportError as e:
        raise RuntimeError(f"tkinter is not available in this Python environment ({e}); edit {os.path.join(project_dir, tracemaker_settings.FILE_NAME)} directly") from None

    result: dict | None = None
    root = tk.Tk()
    root.title("TraceMaker Settings")
    root.resizable(False, False)

    frm = ttk.Frame(root, padding=12)
    frm.grid(sticky="nsew")

    ttk.Label(frm, text=f"Project: {project_dir}", font=("", 9, "italic")).grid(row=0, column=0, columnspan=2, sticky="w", pady=(0, 8))

    v_route_args = tk.StringVar(value=str(initial["route_args"]))
    v_power = tk.StringVar(value=f"{initial['power_width_mm']:g}")
    v_octilinear = tk.BooleanVar(value=bool(initial["octilinear"]))
    v_refill = tk.StringVar(value=_refill_to_str(initial["refill"]))
    v_report = tk.StringVar(value=str(initial["report"]))
    v_reroute = tk.BooleanVar(value=bool(initial["reroute"]))
    v_place = tk.StringVar(value=str(initial["place"]))
    v_place_args = tk.StringVar(value=str(initial["place_args"]))
    v_net_work = tk.StringVar(value=str(initial["net_work"]))

    rows = [
        ("Route options (--time-total, etc.):", ttk.Entry(frm, textvariable=v_route_args, width=36)),
        ("Power trace width (mm, 0 = off):", ttk.Entry(frm, textvariable=v_power, width=14)),
        ("Octilinear 0/45/90 cleanup:", ttk.Checkbutton(frm, variable=v_octilinear)),
        ("Zone refill after commit:", ttk.Combobox(frm, textvariable=v_refill, values=("auto", "true", "false"), state="readonly", width=12)),
        ("Run report:", ttk.Combobox(frm, textvariable=v_report, values=tracemaker_settings.REPORT_MODES, state="readonly", width=12)),
        ("Reroute unlocked copper:", ttk.Checkbutton(frm, variable=v_reroute)),
        ("Placement mode before routing:", ttk.Combobox(frm, textvariable=v_place, values=tracemaker_settings.PLACE_MODES, state="readonly", width=12)),
        ("Extra placement options:", ttk.Entry(frm, textvariable=v_place_args, width=36)),
        ("Selected-net search work:", ttk.Entry(frm, textvariable=v_net_work, width=14)),
    ]
    for i, (label, widget) in enumerate(rows, start=1):
        ttk.Label(frm, text=label).grid(row=i, column=0, sticky="w", padx=(0, 10), pady=3)
        widget.grid(row=i, column=1, sticky="w", pady=3)

    def on_reset():
        d = tracemaker_settings.DEFAULTS
        v_route_args.set(str(d["route_args"]))
        v_power.set(f"{d['power_width_mm']:g}")
        v_octilinear.set(bool(d["octilinear"]))
        v_refill.set(_refill_to_str(d["refill"]))
        v_report.set(str(d["report"]))
        v_reroute.set(bool(d["reroute"]))
        v_place.set(str(d["place"]))
        v_place_args.set(str(d["place_args"]))
        v_net_work.set(str(d["net_work"]))

    def on_save():
        nonlocal result
        try:
            cand = {
                "route_args": v_route_args.get().strip(),
                "power_width_mm": float(v_power.get().strip()),
                "octilinear": bool(v_octilinear.get()),
                "refill": _str_to_refill(v_refill.get()),
                "report": v_report.get(),
                "reroute": bool(v_reroute.get()),
                "place": v_place.get(),
                "place_args": v_place_args.get().strip(),
                "net_work": int(v_net_work.get().strip()),
            }
            for k, v in cand.items():
                cand[k] = tracemaker_settings._check(k, v, "settings")  # noqa: SLF001
        except (ValueError, tracemaker_settings.SettingsError) as e:
            messagebox.showerror("Invalid setting", str(e), parent=root)
            return
        result = cand
        root.destroy()

    btns = ttk.Frame(frm)
    btns.grid(row=len(rows) + 1, column=0, columnspan=2, sticky="e", pady=(12, 0))
    ttk.Button(btns, text="Reset defaults", command=on_reset).pack(side="left", padx=(0, 8))
    ttk.Button(btns, text="Cancel", command=root.destroy).pack(side="left", padx=(0, 8))
    ttk.Button(btns, text="Save", command=on_save).pack(side="left")

    root.bind("<Return>", lambda _e: on_save())
    root.bind("<Escape>", lambda _e: root.destroy())
    root.mainloop()
    return result


def main() -> int:
    from kipy import KiCad

    kicad = KiCad()
    board = kicad.get_board()
    try:
        project_dir = board.get_project().path
    except Exception:  # noqa: BLE001
        project_dir = None
    if not project_dir:
        print("TraceMaker: save the board in a KiCad project folder before editing project settings", file=sys.stderr)
        return 1
    try:
        current, _ = tracemaker_settings.load(project_dir, environ={})
    except tracemaker_settings.SettingsError:
        current = dict(tracemaker_settings.DEFAULTS)
    try:
        updated = edit_settings_dialog(current, project_dir)
    except RuntimeError as e:
        print(f"TraceMaker: {e}", file=sys.stderr)
        return 1
    if updated is None:
        return 0
    path = tracemaker_settings.save(project_dir, updated)
    print(f"TraceMaker: saved settings to {path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
