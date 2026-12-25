#!/usr/bin/env bash
# pass2.sh NAME: incremental TraceMaker route on the refilled output of route_trial.sh NAME, with repair
# windows (fixes pads stranded in pour islands that only appear after the refill), then judge + measure.
set -euo pipefail
cd "$(dirname "$0")/.."
TMROOT=${TMROOT:?set TMROOT to a TraceMaker checkout with a release build}
d=work/$1/pass2; mkdir -p "$d"
cp work/$1/judged/c1.kicad_pcb "$d/in.kicad_pcb"; cp hw/c1/c1.kicad_pro "$d/in.kicad_pro"; cp hw/c1/c1.kicad_dru "$d/in.kicad_dru"
set +e
"$TMROOT/build/release/src/app/tracemaker" route "$d/in.kicad_pcb" -o "$d/routed.kicad_pcb" --json "$d/route.json" \
  --soft-zones --keep-vias-off-pads --work 20000000 --time 1500 --threads 32 \
  --repair on --repair-window-mm 1,2,4,6 --repair-variants 8 > "$d/route.log" 2>&1
echo "pass2 exit $?"; set -e
grep '^repair:\|^soft zones' "$d/route.log" || true
python3 scripts/judge.py "$d/routed.kicad_pcb" "$d/judged" --refill --png > /dev/null
"$TMROOT/scripts/kicad-python" scripts/measure.py "$d/judged/c1.kicad_pcb" "$d/measure" 2>&1 | grep -v Debug
