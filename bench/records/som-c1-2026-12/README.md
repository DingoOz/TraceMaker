# SOM-C1 placement and routing benchmark, 2026-12-16 (M28 evidence, D201)

Board: the SOM-C1 module of [mfiumara/pcb-routing-benchmark](https://github.com/mfiumara/pcb-routing-benchmark). It is a
33 × 31 mm six-layer castellated module with 78 parked footprints, 126 nets and 315 unrouted connections. The brief is to
place and route from scratch, with all parts on top and the J20 edge pads fixed. Done means KiCad
`pcb drc --severity-all --schematic-parity` reports 0 unconnected, 0 errors and parity 0 under the input project's rules.
The archive holds 28 agent submissions; 23 pass.

Engine: `main` at c964439 plus the uncommitted working tree of 2026-12-16 (release build, `tracemaker 0.12.1`).
KiCad 10.0.6 (Docker); the archive pins 10.0.5. `verify.py --drc` reproduces 23/28 passes here, so the judge is sound.
This is a follow-up run, not a blind trial: the published results were visible beforehand, and no placement or copper was
taken from them.

## Result

The board passes. It was measured with the archive's own `scoring/score.py` `measure()` (`scripts/measure.py`). Measured
the same way, the archive's winner reproduces its published figures (160 vias, 733.4 mm, 1.88/12.78 mm).

| | TraceMaker | Winner (astra-script-1) | Passing entries |
|---|--:|--:|---|
| Unconnected / errors / parity | 0 / 0 / 0 | 0 / 0 / 0 | |
| Warnings (excluding 61 environmental `lib_footprint_issues`) | 65 (63 silkscreen) | 0 | mostly 0 |
| Vias (GND) | 351 (223) | 160 | 135–390 |
| Track mm | 983.4 | 733.4 | 733–1202 |
| Decap median / max mm | 7.29 / 21.17 | 1.88 / 12.78 | median 1.80–4.29 |
| RF track total mm (no vias on any) | 71.6 | 10.8 | per arm 9–32 |
| Placer / router / repair-pass seconds | 290 / 122 / 23 | | |

`result.json` has the summary; `final/measure.json` is the full measurement. `final/` also has the placer report and the
two route summaries and logs.

## Pipeline (`scripts/`, run from `<benchmark>/experiments/<name>/scripts/`)

1. `prep.py`: outline centred on J20 (locked); F.Cu footprint-keepout rule areas for the 0.5 mm castellation keep-in;
   unfilled GND zones on F.Cu, In1.Cu and B.Cu with solid pad connection; `c1.kicad_dru` forbids vias on RF50 (routing only).
2. `strip_fp_keepouts.py`, then `tracemaker-place --mode routable --scratch --decap-spread --seed 1 --route-check 3000000
   --route-threads 8 --threads 16 --loop-time 1800`. Then `apply_placement.py` (pcbnew) copies the placement onto the board that
   still has the U.FL keepouts. Without this step the placer fixes the U.FL connectors off the board (H1).
3. `route_trial.sh`: `tracemaker route --soft-zones --keep-vias-off-pads --first-nets <six RF nets> --work 50000000
   --stitch-vias planes --stitch-pitch 0.6 --repair on --seed 1 --threads 16`.
4. `pass2.sh`: incremental `tracemaker route --soft-zones --keep-vias-off-pads --work 20000000 --repair on
   --repair-window-mm 1,2,4,6 --repair-variants 8` on the refilled board.
5. `judge.py`: the `verify.py` DRC on a fresh copy of `input/hardware`, no refill. `measure.py`: the archive scorer.
   `islands.py`: pour islands and the pads in each.

## Trials (`trials.json`; unconnected after the KiCad refill)

| Trial | Placement | Route | Open | Errors |
|---|---|---|--:|--:|
| route-full2 (not judged) | full | GND on In1/In4/B, 10 M | 20 | |
| t2-full2 | full | GND on F/In1/B, thermal reliefs, 10 M | 8 | 54 `starved_thermal` |
| t3-full2-solid | full | solid zone connection, 50 M | 5 | 0 |
| t4 / t5 | full | + `--stitch-vias planes`, pitch 5.08 / 1.0 / 0.6 mm | 5 / 5 / 3 | 0 |
| t6, t7-rt-s1 | routable | + stitch 0.6, `--repair on`, seed 1 | 2 | 0 |
| t7-rt-s2 / s3 | routable | seed 2 / 3 | 4 / 3 | 0 |
| **t8-pass2** | routable | + incremental repair pass | **0** | **0** |
| t9-rt150 (+ pass2) | routable, `--decap-weight 150` | as t7 + pass2 | 15 | 0 |

Full-mode decap sweep (seed 1, median / max mm, HPWL mm): weight 10: 6.62 / 21.09, 1102; 40: 5.84 / 13.64, 981;
150 with spread: 3.38 / 17.86, 1298; 300: 3.51 / 21.47, 1446. The values do not change monotonically with the weight
(80: 8.62 / 17.10).

## Findings that set the M28 items (doc 18 §23)

- **H1.** `src/place/problem.cpp:637` fixes every footprint that owns a keepout, even with `--scratch`. The three U.FL
  footprints stayed 200+ mm off the board; the report said `fixed_outside: 4` and the run still ended "legal".
- **H2.** 12 decoupling ties were made. The scorer pairs 17 capacitors with an IC power pin. C22 (`MODEM_IO_1V8`) and C26
  (`SIM1_VOUT`) are missed by `power_like_name`. The tied caps on VIN and VDD_HOST_1V8 still end 5–21 mm from their IC.
- **H3.** Router-steered refinement undoes the ties: weight 150 gave 3.38 mm in full mode and 6.38 mm after routable mode,
  which also left 15 open.
- **H4.** The RF paths are 6–7× the winner's: the three U.FL connectors land in three corners. `rf_line=3` was detected.
- **H5.** Soft-zone pads in an F.Cu pour count as connected until KiCad refills. Pass 1 left 2 pads in pour islands with
  no via (27 islands; Q1.1 and R66.2). Only a second incremental run with repair windows closed them.
- **H6.** The plane stitching grid had to go down to 0.6 mm to reach the islands: 223 GND vias.
- **H7.** Thermal reliefs on the F.Cu pour gave 54 `starved_thermal`.
- **H8.** HOST_RF and part of RF_MATCH1 were necked to 0.15 mm, below the 0.199 mm RF50 width.
- **H9.** No vias on RF nets needed a hand-written `.kicad_dru` rule.
- **H10.** From parked parts to a passing board took seven steps outside the engine.
- **H11.** 63 silkscreen warnings; no silk handling.
