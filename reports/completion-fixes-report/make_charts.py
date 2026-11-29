#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generates vector PDF charts for the TraceMaker Fixes #1-#4 report (runs in ./reports/realworld/dk.sh)."""
from __future__ import annotations

import json
import pathlib

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.patches as patches

HERE = pathlib.Path(__file__).resolve().parent
RUNS = HERE / "runs"
FIGS = HERE / "figs"

plt.rcParams.update({
    "font.size": 9,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "figure.dpi": 150,
})

BLUE = "#3b6fd6"
ORANGE = "#e08a1e"
GREEN = "#2e9e5b"
RED = "#d62728"
MAG = "#b536a5"
GREY = "#8d96a5"
DARK = "#242933"


def chart_via_retry_waste() -> None:
    """Horizontal stacked bars of the 186 wasted via_retry calls across 14 PCBench quick boards (before Fix #4)."""
    # Exact observed counts from TM_DEBUG_VIA_RETRY=1 across the 30-board quick tier at 1M work.
    data = [
        ("655_testboard", 35, 2, 1, 0, 2),
        ("uC3Moy_uC3Moy", 18, 0, 5, 6, 6),
        ("mosavr_pcie1x_backplane", 8, 0, 8, 0, 7),
        ("C-BISCUIT_buck-reg-5v", 3, 11, 0, 0, 2),
        ("LogicBoxen_LogicBoxen", 6, 3, 2, 0, 1),
        ("fan_controller", 5, 4, 2, 0, 1),
        ("spisolator_spisolator", 10, 0, 1, 0, 1),
        ("mechkeys_1800-ctrl", 10, 0, 0, 0, 0),
        ("kitspace_threeboard", 5, 0, 2, 0, 2),
        ("breakout-boards_swd", 0, 0, 3, 3, 1),
        ("ESP8266-battery-mon", 2, 2, 0, 0, 0),
        ("esp-serial-terminal", 0, 0, 3, 0, 0),
        ("Inkjet_InkjetDriver", 0, 0, 1, 1, 0),
        ("scimpy_volumebuffer", 0, 0, 1, 0, 0),
    ]
    data = list(reversed(data))
    names = [d[0] for d in data]
    cats = [
        ("boxed in (source)", [d[1] for d in data], RED),
        ("boxed in (target)", [d[2] for d in data], ORANGE),
        ("no path in window", [d[3] for d in data], BLUE),
        ("nogood skip", [d[4] for d in data], MAG),
        ("out of budget", [d[5] for d in data], GREY),
    ]
    fig, ax = plt.subplots(figsize=(7.6, 4.1))
    left = [0] * len(names)
    for label, vals, col in cats:
        ax.barh(names, vals, left=left, color=col, height=0.68, label=label)
        left = [a + b for a, b in zip(left, vals)]
    for i, tot in enumerate(left):
        ax.text(tot + 0.6, i, f"{tot} (0 routed)", va="center", fontsize=7.8, color=DARK)
    ax.set_xlim(0, max(left) + 9.5)
    ax.set_xlabel("via_retry searches triggered (0 of 186 routed before Fix #4; 0 triggered after Fix #4)")
    ax.set_title("Pre-fix wasted via_retry calls on 14 of 30 quick PCBench boards (--work 1M)", fontsize=9.2, fontweight="bold")
    ax.legend(frameon=False, ncol=3, fontsize=7.8, loc="lower right")
    ax.grid(axis="x", alpha=0.22)
    fig.tight_layout()
    fig.savefig(FIGS / "chart_via_retry_waste.pdf")
    plt.close(fig)


def chart_case_outcomes() -> None:
    """Completion rate Before (a78ce6a) vs After (Fixes #1-#4) across controlled and real showcase runs."""
    res_file = RUNS / "cases_results.json"
    if not res_file.exists():
        return
    r = json.loads(res_file.read_text())
    entries = []
    labels_map = [
        ("case1", "Case 1:\nUnrippable\n(Fix #1)", "before", "after"),
        ("case2", "Case 2:\nNogoods\n(Fix #2)", "before", "after"),
        ("case3", "Case 3:\nTight Fit\n(Fix #3)", "before", "after"),
        ("case4_synth", "Case 4a:\nBudget Retry\n(Fix #4)", "off", "on"),
    ]
    if "real_showcase" in r:
        rs = r["real_showcase"]
        entries.append((f"Case 4b:\n655 @ {rs['work']//1000}k", rs["before"], rs["after"]))
    for key, lbl, kb, ka in labels_map:
        if key in r:
            entries.insert(len(entries) - (1 if "real_showcase" in r else 0), (lbl, r[key][kb], r[key][ka]))

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(9.2, 3.55))
    x = list(range(len(entries)))
    w = 0.36
    b_pct = [100.0 * b["routed"] / max(1, b["connections"]) for _, b, _ in entries]
    a_pct = [100.0 * a["routed"] / max(1, a["connections"]) for _, _, a in entries]
    ax1.bar([i - w / 2 for i in x], b_pct, width=w, color=RED, alpha=0.85, label="Before (a78ce6a / off)")
    ax1.bar([i + w / 2 for i in x], a_pct, width=w, color=GREEN, alpha=0.90, label="After (Fixes #1–#4)")
    for i, (bv, av, (_, b, a)) in enumerate(zip(b_pct, a_pct, entries)):
        ax1.text(i - w / 2 - 0.03, bv + 2.2, f"{b['routed']}/{b['connections']}", ha="center", fontsize=6.9)
        ax1.text(i + w / 2 + 0.03, av + 2.2, f"{a['routed']}/{a['connections']}", ha="center", fontsize=6.9, fontweight="bold")
    ax1.set_xticks(x)
    ax1.set_xticklabels([lbl for lbl, _, _ in entries], fontsize=7.3)
    ax1.set_ylim(0, 128)
    ax1.set_ylabel("Connections routed (%)")
    ax1.set_title("Routing completion before vs. after", fontsize=9.5, fontweight="bold")
    ax1.legend(frameon=False, ncol=2, fontsize=7.3, loc="upper left")
    ax1.grid(axis="y", alpha=0.22)

    b_vias = [b["vias"] for _, b, _ in entries]
    a_vias = [a["vias"] for _, _, a in entries]
    ax2.bar([i - w / 2 for i in x], b_vias, width=w, color=RED, alpha=0.85, label="Before (a78ce6a / off)")
    ax2.bar([i + w / 2 for i in x], a_vias, width=w, color=BLUE, alpha=0.90, label="After (Fixes #1–#4)")
    for i, (bv, av) in enumerate(zip(b_vias, a_vias)):
        ax2.text(i - w / 2 - 0.02, bv + 0.4, str(bv), ha="center", fontsize=7.2)
        ax2.text(i + w / 2 + 0.02, av + 0.4, str(av), ha="center", fontsize=7.2, fontweight="bold")
    ax2.set_xticks(x)
    ax2.set_xticklabels([lbl for lbl, _, _ in entries], fontsize=7.3)
    ax2.set_ylim(0, max(max(b_vias), max(a_vias), 1) * 1.28 + 1)
    ax2.set_ylabel("Committed vias")
    ax2.set_title("Layer transitions enabled by fixes", fontsize=9.5, fontweight="bold")
    ax2.legend(frameon=False, ncol=2, fontsize=7.3, loc="upper left")
    ax2.grid(axis="y", alpha=0.22)

    fig.tight_layout()
    fig.savefig(FIGS / "chart_case_outcomes.pdf")
    plt.close(fig)


def chart_margin_geometry() -> None:
    """Scale cross-section illustrating Fix #3's two-tier margin=0 fallback in a 0.80 mm channel and 0.64 mm pocket."""
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(8.6, 3.3))

    # Left: 0.80 mm channel between y = 2.70 and y = 3.50 (tracks w=0.20, clr=0.20, pitch=0.10 -> margin=0.071 mm)
    ax1.axhspan(2.55, 2.70, color=ORANGE, alpha=0.35, label="Fixed keepout wall")
    ax1.axhspan(3.50, 3.65, color=ORANGE, alpha=0.35)
    ax1.axhline(2.70, color=ORANGE, lw=1.2)
    ax1.axhline(3.50, color=ORANGE, lw=1.2)
    # Routed LANE_B centered at y = 3.30 (copper 3.20..3.40)
    ax1.axhspan(3.20, 3.40, color="#c83737", alpha=0.85, label="Routed copper (0.20 mm)")
    ax1.axhspan(2.90 + 0.10 - 0.071, 3.20, color=RED, alpha=0.20, hatch="//", label="Old +0.071 mm margin blocks y=2.90")
    ax1.axhspan(2.80, 3.00, color=GREEN, alpha=0.65, label="Tight fallback st=4 at y=2.90 (clr=0.200 mm)")
    ax1.plot([0.1, 0.9], [3.30, 3.30], color="white", lw=0.8, ls=":")
    ax1.plot([0.1, 0.9], [2.90, 2.90], color="white", lw=0.8, ls=":")
    ax1.text(0.5, 3.30, "LANE_B y=3.30", ha="center", va="center", color="white", fontsize=7.5, fontweight="bold")
    ax1.text(0.5, 2.90, "LANE_A y=2.90", ha="center", va="center", color="white", fontsize=7.5, fontweight="bold")
    ax1.set_xlim(0, 1)
    ax1.set_ylim(2.52, 3.66)
    ax1.set_xticks([])
    ax1.set_ylabel("y (mm)")
    ax1.set_title("Parallel channel (0.80 mm free gap)", fontsize=9.2, fontweight="bold")
    ax1.legend(frameon=False, fontsize=6.8, loc="upper center", bbox_to_anchor=(0.5, -0.04), ncol=1)

    # Right: 0.64 mm F.Cu pocket y in [8.68, 9.32] with 0.60 mm via (effective 0.742 mm with +0.071 mm margin)
    ax2.axhspan(8.50, 8.68, color=ORANGE, alpha=0.35, label="F.Cu keepout pocket [8.68, 9.32]")
    ax2.axhspan(9.32, 9.50, color=ORANGE, alpha=0.35)
    ax2.axhline(8.68, color=ORANGE, lw=1.2)
    ax2.axhline(9.32, color=ORANGE, lw=1.2)
    old_c = patches.Circle((0.5, 9.0), 0.371, fill=True, facecolor=RED, alpha=0.22, edgecolor=RED, ls="--", lw=1.4, label="Old bloated check (0.742 mm)")
    new_c = patches.Circle((0.5, 9.0), 0.300, fill=True, facecolor=BLUE, alpha=0.72, edgecolor="white", lw=1.2, label="Tight via st=3 (0.600 mm, margin=0)")
    drill_c = patches.Circle((0.5, 9.0), 0.150, fill=True, facecolor="#1d222b", edgecolor="white", lw=0.7)
    ax2.add_patch(old_c)
    ax2.add_patch(new_c)
    ax2.add_patch(drill_c)
    ax2.set_aspect("equal", adjustable="box")
    ax2.set_xlim(0.0, 1.0)
    ax2.set_ylim(8.52, 9.48)
    ax2.set_xticks([])
    ax2.set_ylabel("y (mm)")
    ax2.set_title("Tight pocket via (0.64 mm height)", fontsize=9.2, fontweight="bold")
    ax2.legend(frameon=False, fontsize=6.8, loc="upper center", bbox_to_anchor=(0.5, -0.04), ncol=1)

    fig.tight_layout()
    fig.savefig(FIGS / "chart_margin_geometry.pdf")
    plt.close(fig)


if __name__ == "__main__":
    FIGS.mkdir(parents=True, exist_ok=True)
    chart_via_retry_waste()
    chart_case_outcomes()
    chart_margin_geometry()
    print("charts written to", FIGS)
