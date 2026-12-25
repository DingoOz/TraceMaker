#!/usr/bin/env python3
"""Run with KiCad's python (pcbnew). Copy every footprint's position, orientation and side from PLACED
onto BASE (which keeps footprint-owned keepouts; pcbnew moves them with their footprint), save to OUT.
   apply_placement.py BASE PLACED OUT"""
import sys
import pcbnew
base = pcbnew.LoadBoard(sys.argv[1])
placed = pcbnew.LoadBoard(sys.argv[2])
src = {fp.GetReference(): fp for fp in placed.GetFootprints()}
moved = 0
for fp in base.GetFootprints():
    p = src[fp.GetReference()]
    if fp.GetLayer() != p.GetLayer():
        fp.Flip(fp.GetPosition(), pcbnew.FLIP_DIRECTION_LEFT_RIGHT)
    if fp.GetPosition() != p.GetPosition() or fp.GetOrientation() != p.GetOrientation():
        moved += 1
    fp.SetOrientation(p.GetOrientation())
    fp.SetPosition(p.GetPosition())
pcbnew.SaveBoard(sys.argv[3], base)
print(f'applied placement to {moved} footprint(s)')
