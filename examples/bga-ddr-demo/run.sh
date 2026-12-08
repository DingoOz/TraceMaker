#!/usr/bin/env bash
set -euo pipefail
DIR="$(cd "$(dirname "$0")" && pwd)"
TM="${TRACEMAKER:-$(cd "$DIR/../.." && pwd)/build/release/src/app/tracemaker}"

"$TM" route "$DIR/bga_ddr_demo.kicad_pcb" -o "$DIR/bga_ddr_demo_routed.kicad_pcb" \
  --json "$DIR/run.json" \
  --swap-report "$DIR/swaps.json" \
  --work 5000000 --variants 4 --threads 4 \
  --no-tracks-on In1.Cu,In4.Cu \
  --diff-pairs \
  --xsignals --xsignal-group "DDR_DQ=DQ[0-7]" --xsignal-skew-mm 1.0 \
  --route-guides \
  --swap-pins "U1:B1,C1,D1,E1,F1,G1,H1,J1" --auto-swap-passives \
  --max-neck-mm 1.5 \
  --return-paths "DQ*,DDR_*,USB_*"

if command -v kicad-cli >/dev/null 2>&1; then
  kicad-cli pcb drc --refill-zones --format json --severity-all -o "$DIR/drc.json" "$DIR/bga_ddr_demo_routed.kicad_pcb"
fi
