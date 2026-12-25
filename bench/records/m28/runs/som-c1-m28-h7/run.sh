#!/usr/bin/env bash
# H7 check: route the thermal-relief board with and without --thermal-lanes; KiCad DRC after a refill.
set -u
cd "$(dirname "$0")"
TM=<home>/Programming/TraceMaker-m28/build/release/src/app/tracemaker
for arm in plain lanes; do
  mkdir -p $arm; cp c1.kicad_pcb c1.kicad_pro $arm/
  extra=""; [ $arm = lanes ] && extra="--thermal-lanes"
  ( $TM route $arm/c1.kicad_pcb -o $arm/routed.kicad_pcb --soft-zones --keep-vias-off-pads --stitch-vias islands --island-repair --pour-after F.Cu \
      --repair on --repair-window-mm 1,2,4,6 --repair-variants 8 --work 50000000 --time 600 --seed 1 --threads 12 --rf-nets auto --no-tracks-on In1.Cu $extra > $arm/route.log 2>&1
    cp $arm/c1.kicad_pro $arm/routed.kicad_pro
    kicad-cli pcb drc --refill-zones --save-board --severity-all --format json -o $arm/drc.json $arm/routed.kicad_pcb > /dev/null 2>&1
    python3 - $arm <<'PY'
import json, sys, collections
d = json.load(open(sys.argv[1] + '/drc.json'))
c = collections.Counter(v['type'] for v in d['violations'])
print(sys.argv[1], 'unconnected', len(d['unconnected_items']), 'starved_thermal', c.get('starved_thermal', 0), 'errors',
      sum(v['severity'] == 'error' for v in d['violations']))
PY
  ) &
done
wait
grep -h "thermal lanes\|^routed\|starved" */route.log | cut -c1-200
