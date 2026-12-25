#!/usr/bin/env python3
"""Prepare the SOM-C1 input board for TraceMaker.

Adds only what the brief fixes or allows, and no placement:
  - Edge.Cuts outline 33 x 31 mm centred on J20 (J20's origin is the module centre); J20 locked in place.
  - Castellation keep-in: footprint-keepout rule areas on F.Cu between the outline and a rectangle 0.5 mm
    inside the J20 pads' inner edges (pads are 2 x 1 mm centred on the edge -> inner edge at 15.5 / 14.5 mm).
  - GND (unfilled; refilled later): F.Cu pour (U.FL lugs connect only through it), In1.Cu plane (RF reference), B.Cu.
    Solid pad connections: TraceMaker does not model thermal spokes (starved_thermal otherwise).
  - c1.kicad_dru: no vias on RF50 nets.

  prep.py IN.kicad_pcb OUT.kicad_pcb
"""
import re
import sys
import uuid

HW, HH = 16.5, 15.5          # half outline
KX, KY = 15.5 - 0.5, 14.5 - 0.5  # keep-in half extents for top parts
EDGE_CLR = 0.25


def u():
    return str(uuid.uuid4())


def zone_gnd(layer, x0, y0, x1, y1):
    return f'''	(zone
		(net "GND")
		(layer "{layer}")
		(uuid "{u()}")
		(name "GND_{layer.replace('.', '_')}")
		(hatch edge 0.5)
		(connect_pads yes
			(clearance 0.15)
		)
		(min_thickness 0.127)
		(fill
			(thermal_gap 0.25)
			(thermal_bridge_width 0.25)
			(island_removal_mode 0)
		)
		(polygon
			(pts
				(xy {x0} {y0}) (xy {x1} {y0}) (xy {x1} {y1}) (xy {x0} {y1})
			)
		)
	)
'''


def keepout(x0, y0, x1, y1):
    return f'''	(zone
		(layer "F.Cu")
		(uuid "{u()}")
		(name "castellation_keepin")
		(hatch edge 0.5)
		(connect_pads
			(clearance 0)
		)
		(min_thickness 0.25)
		(keepout
			(tracks allowed)
			(vias allowed)
			(pads allowed)
			(copperpour allowed)
			(footprints not_allowed)
		)
		(placement
			(enabled no)
			(sheetname "")
		)
		(fill
			(thermal_gap 0.5)
			(thermal_bridge_width 0.5)
			(island_removal_mode 0)
		)
		(polygon
			(pts
				(xy {x0} {y0}) (xy {x1} {y0}) (xy {x1} {y1}) (xy {x0} {y1})
			)
		)
	)
'''


def main():
    src, dst = sys.argv[1], sys.argv[2]
    t = open(src).read()
    i = t.index('(property "Reference" "J20"')
    s = t.rfind('\n\t(footprint', 0, i)
    hdr_end = t.index('\n', s + 1)
    at = re.search(r'\(at ([\-\d\.]+) ([\-\d\.]+)\)', t[s:i])
    cx, cy = float(at.group(1)), float(at.group(2))
    # lock J20
    if '(locked yes)' not in t[s:i]:
        t = t[:hdr_end] + '\n\t\t(locked yes)' + t[hdr_end:]
    r = lambda v: round(v, 4)
    x0, y0, x1, y1 = r(cx - HW), r(cy - HH), r(cx + HW), r(cy + HH)
    kx0, ky0, kx1, ky1 = r(cx - KX), r(cy - KY), r(cx + KX), r(cy + KY)
    add = f'''	(gr_rect
		(start {x0} {y0})
		(end {x1} {y1})
		(stroke
			(width 0.05)
			(type default)
		)
		(fill no)
		(layer "Edge.Cuts")
		(uuid "{u()}")
	)
'''
    # four keep-in strips (top, bottom, left, right)
    add += keepout(x0, y0, x1, ky0) + keepout(x0, ky1, x1, y1) + keepout(x0, ky0, kx0, ky1) + keepout(kx1, ky0, x1, ky1)
    e = EDGE_CLR
    for layer in ("F.Cu", "In1.Cu", "B.Cu"):
        add += zone_gnd(layer, r(x0 + e), r(y0 + e), r(x1 - e), r(y1 - e))
    j = t.rindex('\t(embedded_fonts no)\n)')
    t = t[:j] + add + t[j:]
    open(dst, 'w').write(t)
    print(f"J20 centre ({cx}, {cy}); outline ({x0},{y0})-({x1},{y1}); keep-in ({kx0},{ky0})-({kx1},{ky1})")


if __name__ == '__main__':
    main()
