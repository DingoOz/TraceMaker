# SPDX-License-Identifier: GPL-3.0-or-later
"""KiCad 10 IPC action plugin: route all nets inside the selected region (bounding box of selected items or graphic rectangle)."""
from __future__ import annotations

import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

BBox = tuple[int, int, int, int]  # (xmin, ymin, xmax, ymax) in nanometres


def _item_bbox(item) -> BBox | None:
    """Extracts an axis-aligned bounding box (xmin, ymin, xmax, ymax) from a kipy board item."""
    if hasattr(item, "top_left") and hasattr(item, "bottom_right"):
        a, b = item.top_left, item.bottom_right
        return (min(a.x, b.x), min(a.y, b.y), max(a.x, b.x), max(a.y, b.y))
    if hasattr(item, "bounding_box") and callable(item.bounding_box):
        bb = item.bounding_box()
        if bb is not None and hasattr(bb, "pos") and hasattr(bb, "size"):
            x0, y0 = bb.pos.x, bb.pos.y
            return (x0, y0, x0 + bb.size.x, y0 + bb.size.y)
    if hasattr(item, "start") and hasattr(item, "end"):
        a, b = item.start, item.end
        return (min(a.x, b.x), min(a.y, b.y), max(a.x, b.x), max(a.y, b.y))
    if hasattr(item, "position"):
        p = item.position
        return (p.x, p.y, p.x, p.y)
    return None


def _in_bbox(x: int, y: int, bb: BBox) -> bool:
    return bb[0] <= x <= bb[2] and bb[1] <= y <= bb[3]


def region_from_selection(board) -> BBox | None:
    """Computes the union bounding box of the current KiCad selection, or None if empty."""
    boxes = [bb for it in board.get_selection() if (bb := _item_bbox(it)) is not None]
    if not boxes:
        return None
    return (
        min(b[0] for b in boxes),
        min(b[1] for b in boxes),
        max(b[2] for b in boxes),
        max(b[3] for b in boxes),
    )


def nets_in_region(board, bb: BBox) -> list[str]:
    """Returns sorted net names that have a pad, track endpoint, or via inside `bb`."""
    nets: set[str] = set()
    for fp in board.get_footprints():
        fp_pos = getattr(fp, "position", None)
        defn = getattr(fp, "definition", None)
        pads = getattr(defn, "pads", None) or []
        for pad in pads:
            net = getattr(pad, "net", None)
            if net is None or not getattr(net, "name", ""):
                continue
            pos = getattr(pad, "position", None) or fp_pos
            if pos is not None and _in_bbox(pos.x, pos.y, bb):
                nets.add(net.name)
    for tr in board.get_tracks():
        net = getattr(tr, "net", None)
        if net is None or not getattr(net, "name", ""):
            continue
        if _in_bbox(tr.start.x, tr.start.y, bb) or _in_bbox(tr.end.x, tr.end.y, bb):
            nets.add(net.name)
    for via in board.get_vias():
        net = getattr(via, "net", None)
        if net is None or not getattr(net, "name", ""):
            continue
        if _in_bbox(via.position.x, via.position.y, bb):
            nets.add(net.name)
    return sorted(nets)


def main() -> int:
    from kipy import KiCad

    import tracemaker_settings
    from tracemaker_route import build_items, find_binary
    from tracemaker_route_nets import ensure_daemon, fingerprint, request, route_in_daemon, socket_path

    exe = find_binary()
    if not exe:
        print("TraceMaker: no tracemaker binary found (set TRACEMAKER)", file=sys.stderr)
        return 1
    kicad = KiCad()
    board = kicad.get_board()
    bb = region_from_selection(board)
    if bb is None:
        print("TraceMaker: select a graphic rectangle or items defining the region to route")
        return 0
    nets = nets_in_region(board, bb)
    if not nets:
        print("TraceMaker: no pads, tracks, or vias with nets found inside the selected region")
        return 0

    sock_path = socket_path(exe)
    ensure_daemon(exe, sock_path)
    try:
        project_dir = board.get_project().path
    except Exception:  # noqa: BLE001
        project_dir = None
    try:
        settings, _ = tracemaker_settings.load(project_dir)
    except tracemaker_settings.SettingsError as e:
        print(f"TraceMaker: {e}", file=sys.stderr)
        return 1

    key = os.path.join(project_dir or "", board.name)
    fp = fingerprint(board, project_dir)

    def save_copy(tmp: str) -> str:
        path = os.path.join(tmp, "board.kicad_pcb")
        board.save_as(path, overwrite=True, include_project=True)
        return path

    t0 = time.time()
    res, diff, sid, reused = route_in_daemon(sock_path, key, fp, save_copy, nets, settings["net_work"])
    if not res.get("committed"):
        print(f"TraceMaker region ({len(nets)} nets): nothing added ({res.get('reason', 'no route')}); "
              f"{res.get('open_after', '?')} connections left open ({time.time() - t0:.1f} s, {'warm' if reused else 'new'} session)")
        request(sock_path, {"op": "mark", "session": sid, "fingerprint": fp})
        return 0
    new = build_items(board, diff)
    commit = board.begin_commit()
    board.create_items(new)
    board.push_commit(commit, f"TraceMaker: route region ({len(nets)} nets)")
    request(sock_path, {"op": "mark", "session": sid, "fingerprint": fingerprint(board, project_dir)})
    print(f"TraceMaker region ({len(nets)} nets): added {len(diff['tracks'])} tracks and {len(diff['vias'])} vias, "
          f"{res.get('routed', 0)}/{res.get('connections', 0)} routed, {res.get('open_after', 0)} still open ({time.time() - t0:.1f} s, "
          f"{'warm' if reused else 'new'} session)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
