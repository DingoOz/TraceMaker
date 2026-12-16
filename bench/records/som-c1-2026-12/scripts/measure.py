#!/usr/bin/env python3
"""Run with KiCad's python. Measure a board with the benchmark's own scoring/score.py functions
(setup_work's file layout, its DRC command, measure()), without touching the frozen archive.

  measure.py BOARD.kicad_pcb OUTDIR
"""
import json
import pathlib
import shutil
import subprocess
import sys

EXP = pathlib.Path(__file__).resolve().parents[1]
ROOT = EXP.parents[1]
sys.path.insert(0, str(EXP / 'deps'))
sys.path.insert(0, str(ROOT / 'scoring'))
import score  # noqa: E402  (imports pcbnew, wx, shapely; defines functions only)
import pcbnew as pcb  # noqa: E402
import wx  # noqa: E402

board_in, out = pathlib.Path(sys.argv[1]).resolve(), pathlib.Path(sys.argv[2]).resolve()
work = out / 'work'
if work.exists():
    shutil.rmtree(work)
work.mkdir(parents=True)
# same layout as score.setup_work: input schematics, the board, the input project, absolute lib tables
for src in score.INPUT.glob('*.kicad_sch'):
    shutil.copy2(src, work / src.name)
shutil.copy2(board_in, work / 'c1.kicad_pcb')
shutil.copy2(score.INPUT / 'c1.kicad_pro', work / 'c1.kicad_pro')
(work / 'fp-lib-table').write_text('(fp_lib_table (version 7) (lib (name "fiumaralabs")(type "KiCad")(uri "' + str(score.LIB) + '")(options "")(descr "")))\n')
(work / 'sym-lib-table').write_text('(sym_lib_table (version 7) (lib (name "fiumaralabs")(type "KiCad")(uri "' + str(score.R / 'input/hardware/lib/symbols/fiumaralabs.kicad_sym') + '")(options "")(descr "")))\n')
cmd = ['kicad-cli', 'pcb', 'drc', '--severity-all', '--schematic-parity', '--format', 'json', '-o', str(out / 'drc.json'), str(work / 'c1.kicad_pcb')]
subprocess.run(cmd, check=True, stdout=subprocess.DEVNULL)
# no wx.App: measure() needs none, and the container has no display
base_board = pcb.LoadBoard(str(score.INPUT / 'c1.kicad_pcb'))
base = {f.GetReference(): f for f in base_board.GetFootprints()}
_, pins, rf_paths = score.netlist()
res = score.measure(work / 'c1.kicad_pcb', 'tracemaker-1', {'board_exists': True}, base, pins, rf_paths)
res['drc'] = score.drc_summary(out / 'drc.json', {'command': ' '.join(cmd[:-1])})
(out / 'measure.json').write_text(json.dumps(res, indent=1, default=str))
r, d = res['routing'], res['drc']
print(json.dumps({
    'drc': {k: d[k] for k in ('unconnected', 'errors', 'warnings', 'parity', 'warnings_by_type')},
    'area_mm2': res['board']['area_mm2'], 'top/bottom': (res['footprints']['top'], res['footprints']['bottom']),
    'vias': r['via_count'], 'gnd_vias': res['ground_stitching']['gnd_vias'], 'track_mm': round(r['track_length_mm'], 1),
    'track_mm_per_layer': {k: round(v, 1) for k, v in r['length_mm_per_layer'].items()},
    'decap_median_max_mm': (round(res['decoupling']['median_mm'], 2), round(res['decoupling']['max_mm'], 2)),
    'rf': {n: {'vias': v['vias'], 'len': round(v['length_mm'], 2), 'widths': v['widths_mm'],
               'gnd_ref_pct': round(v['gnd_reference_centerline_pct'] or 0, 1)} for n, v in res['rf']['nets'].items()},
    'rf_total_mm': round(sum(v['length_mm'] for v in res['rf']['nets'].values()), 2),
    'courtyard_overlaps': len(res['placement_checks']['courtyard_overlaps']),
    'within_0_5mm_castellation': [x['reference'] for x in res['placement_checks']['within_0_5mm_castellation']],
    'pad_geometry_changes': len(res['pad_geometry_changes']), 'netlist_pad_mismatches': len(res['netlist_pad_mismatches']),
    'j20_identical': res['j20']['identical_relative_positions_numbering_nets'],
}, indent=1))
