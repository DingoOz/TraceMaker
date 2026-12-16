#!/usr/bin/env bash
# route_trial.sh PLACED.kicad_pcb (placer output, keepouts stripped) NAME [extra route args...]
# Applies the placement to the prepared board (keepouts restored by pcbnew), routes with TraceMaker,
# then judges like verify.py after a zone refill. Everything goes to work/NAME/.
set -euo pipefail
cd "$(dirname "$0")/.."
TMROOT=${TMROOT:?set TMROOT to a TraceMaker checkout with a release build}
placed=$1; name=$2; shift 2
d=work/$name; mkdir -p "$d"
"$TMROOT/scripts/kicad-python" scripts/apply_placement.py hw/c1/c1.kicad_pcb "$placed" "$d/placed.kicad_pcb" 2>&1 | grep -v Debug
cp hw/c1/c1.kicad_pro "$d/placed.kicad_pro"; cp hw/c1/c1.kicad_dru "$d/placed.kicad_dru"
RF='/Modem and SIM/LTE_ANT,/GNSS/GNSS_ANT,/Host and flash/HOST_RF,/Host and flash/RF_MATCH1,/Host and flash/RF_MATCH2,/Host and flash/BLE_UFL'
start=$(date +%s)
set +e
/usr/bin/time -f "%e s wall" "$TMROOT/build/release/src/app/tracemaker" route "$d/placed.kicad_pcb" -o "$d/routed.kicad_pcb" \
  --json "$d/route.json" --soft-zones --keep-vias-off-pads --first-nets "$RF" "$@" > "$d/route.log" 2>&1
echo "route exit $?  ($(( $(date +%s) - start )) s)"
set -e
grep '^routed ' "$d/route.log" || true
python3 scripts/judge.py "$d/routed.kicad_pcb" "$d/judged" --refill --png
