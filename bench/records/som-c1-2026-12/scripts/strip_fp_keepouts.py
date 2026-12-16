#!/usr/bin/env python3
"""Remove keepout zones owned by footprints (the three U.FL connectors), so TraceMaker's placer
treats those parts as movable. Placement only: apply_placement.py puts the placer's positions back onto
the board that still has the keepouts.   strip_fp_keepouts.py IN OUT"""
import re, sys
t = open(sys.argv[1]).read()
n = 0
def strip(m):
    global n
    n += 1
    return ''
# footprint-level zones are indented two tabs inside a footprint block
t2 = re.sub(r'\n\t\t\(zone\n.*?\n\t\t\)(?=\n)', strip, t, flags=re.S)
open(sys.argv[2], 'w').write(t2)
print(f'removed {n} footprint keepout zone(s)')
