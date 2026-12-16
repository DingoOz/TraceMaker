# M28: from parked parts to a finished module (2026-12-16, D202)

The features of doc 18 §23 (H1–H11), measured on the SOM-C1 module of
[mfiumara/pcb-routing-benchmark](https://github.com/mfiumara/pcb-routing-benchmark). The baseline is
`bench/records/som-c1-2026-12`, which passed only after seven manual steps.

Engine: branch `m28-som-c1-roadmap` off `main` at c964439, uncommitted working tree (release build, `tracemaker 0.12.1`). KiCad
10.0.6 (Docker). Measured with the archive's own `scoring/score.py` `measure()` (`bench/som_c1_measure.py`) and judged as the
archive's `verify.py` judges: a fresh copy of the input with only `c1.kicad_pcb` replaced, `kicad-cli pcb drc --severity-all
--schematic-parity`, no refill.

## Result: the gate is not met

`tracemaker build` takes the archive's untouched input to a judged board in one command (`bench/som_c1.py`, about 15–30 min).
No run passes KiCad's check yet. Every failing connection is on U5 (the host SoC) or in an F.Cu pour pocket beside it.

| Run (`runs/`) | Recipe beyond the default build | Unconnected / errors / parity | Vias (GND) | Track mm | Decap median / max mm | RF mm | Silk warnings |
|---|---|--:|--:|--:|--:|--:|--:|
| som-c1-m28-hold1500 | (default: `--decap-hold-pct 1500`) | 10 / 0 / 0 | 117 (11) | 921.0 | 1.65 / 11.61 | 47.1 | 4 |
| som-c1-m28-hold400 | `--decap-hold-pct 400` | 7 / 0 / 0 | 117 (11) | 905.1 | 3.08 / 14.35 | 47.1 | 1 |
| som-c1-m28-r10 | placer `--rounds 10` | 11 / 0 / 0 | 117 (10) | 956.5 | 1.65 / 11.61 | 47.0 | 4 |
| som-c1-m28-so1-r10 | placer `--rounds 10 --decap-hold-standoff-mm 1` | 16 / 0 / 0 | 102 (16) | 815.3 | 2.53 / 11.63 | 36.8 | 4 |
| som-c1-m28-pa | hold1500's placement, routed with `--pour-after F.Cu` | 8 / 0 / 0 | 226 (136) | 1003.4 | 1.65 / 11.61 | 42.5 | 4 |
| som-c1-m28-cc04-pa | placer `--courtyard-clearance-mm 0.4`, route `--pour-after F.Cu` | no legal placement (16–18 parts unplaced) | | | | | |
| som-c1-m28-cc03-pa | placer `--courtyard-clearance-mm 0.3`, route `--pour-after F.Cu` | no legal placement (12 parts unplaced) | | | | | |
| som-c1-m28-h7 plain | hold1500's placement, thermal reliefs on F.Cu, `--pour-after F.Cu` | 11 / 16 / 0 (16 `starved_thermal`) | 239 | | | | |
| som-c1-m28-h7 lanes | as plain with `--thermal-lanes` | 18 / 16 / 0 (16 `starved_thermal`) | 224 | | | | |
| *som-c1-2026-12 (baseline, 7 manual steps)* | | *0 / 0 / 0* | *351 (223)* | *983.4* | *7.29 / 21.17* | *71.6* | *63* |
| *Winner (astra-script-1)* | | *0 / 0 / 0* | *160* | *733.4* | *1.88 / 12.78* | *10.8* | *0* |

Against the baseline, every one-command run has fewer vias (102–226 against 351) and much closer decoupling caps
(median 1.65–3.08 against 7.29 mm; four of the five beat the winner's 1.88 mm median or 12.78 mm max), shorter RF (37–47
against 72 mm) and 1–4 silkscreen warnings (63). None is complete.

Trials on the way, with the experiment scripts of the baseline record (`route_m28.sh`, placement by hand, then one route run):

| Trial | Placement | Unconnected | Vias (GND) | Decap median / max | RF mm | Note |
|---|---|--:|--:|--:|--:|---|
| r2 | H1 only (keepout parts movable), `--decap-spread` | **0** | 140 (22) | 6.62 / 21.09 | 87.2 | passes in **one route run** (island repair closed the last 5); `tracemaker silk` then 0 silk warnings, still 0/0/0 |
| r3 | held ties, pin types, hold 1500 | 16 | 122 (11) | 1.58 / 11.16 | 32.6 | HOST_RF not routed |
| r4 | as r3 with `--rf-nets auto` | 11 | 118 (19) | 2.16 / 14.02 | 48.6 | |

## What the runs show

- **H1, H5, H6, H8, H10 work on SOM-C1.** r2 is the first SOM-C1 board that passes from one route run: the keepout-owning U.FL
  connectors are placed by the engine (their zones move with them; 0 nm difference against pcbnew's own move), island repair
  closes the pour islands the refill leaves, RF copper stays at 0.199 mm, and `tracemaker silk` removes all 61 silkscreen
  warnings without touching the copper (still 0/0/0).
- **Tight decoupling and a routable U5 pull against each other.** Every placement with held ties (median ≤ 3.1 mm) leaves 7–16
  connections open, all at U5: its crystal (XC1/XC2), flash CS, carrier SPI/I2C/SWD and GNSS UART. The placement that passes
  has its caps 6.6 mm out.
- **The placer's route check measured the wrong problem.** Without `--route-planes` it routed GND pads as tracks (315
  connections; the route has 147) and preferred the placements the route could not finish (h4: 289/315 in the check, 11 open
  after routing). With it the check counts 147 and its order of placements matches the route's.
- **The F.Cu pour pockets are made during routing.** Island stitching found 3–5 cut-off F.Cu pieces in every failing run and
  tied none: every candidate site in them is blocked on In2–B.Cu by tracks under the pocket (counts now in the log). With
  `--pour-after F.Cu` no pocket is left (0 islands), at the price of a via per GND pad (226 vias); the U5 signals stay open.
- **RF needs placement work beyond a weight.** Full-mode grids (`grids/`) over RF weight 80–3000 and decap hold off/400/1500 give an
  RF HPWL of 28–65 mm, and two seeds of one setting differ by up to 18 mm. The U.FL connector of LTE lands across U3 from its
  pin; at weight 1500 U3 turns and LTE_ANT drops to 5.5 mm while the host chain stretches.
- **More placement rounds do not converge**: rounds 3–10 give 10–31 unrouted against round 2's 10.
- **Thermal lanes (H7) do not help here** (`runs/som-c1-m28-h7/`). With thermal reliefs on the F.Cu pour (hold1500's placement,
  `--pour-after F.Cu`), KiCad reports 16 `starved_thermal` with and without `--thermal-lanes`; the lanes cost 7 connections
  (11 → 18 unconnected; 19 → 27 open after the main pass) and five times the time (674 → 3,381 s: 290 positional rule areas are
  evaluated on every new track and via). 14 of the 16 starved pads are J20's castellated edge pads, half outside the outline:
  the spokes toward the edge reach no fill, so they starve whatever the routing does. The engine's own starved-thermal check
  reports 0–1 of them, a parity gap at the board edge. Solid connections (as the baseline used) avoid it.
- **Global spacing has no room**: 0.3 and 0.4 mm courtyard clearance (default 0.25) leave 12 and 16–18 parts unplaced.

## Regression checks

- `quick` tier (`quick/compare.md`, the final code against c964439, 2026-12-16): 30/30 routed boards byte-identical with the new
  options off; clean 16 → 16. Router seconds differ with machine load only.
- The changed decoupling detection (a capacitor has two *terminals*, not two pads) changes the ties of 1 board in the 3,471
  PCBench files (kitspace_d20_r0.1: 63 caps whose footprints have paste-only pads).
- `ctest --preset release`: all pass but `route_rule_warnings`, which fails the same way at c964439 (not this work).
- Not run: `mid` tier, the placement set comparison, a second module board.

## Files

- `runs/<run>/`: `summary.json` and `table.md` (from `bench/som_c1.py`), `build.json`, the placer's `place.json` and `place.log`,
  `route.json`, `route-summary.log` (the stage lines of the route log) and the scorer's `measure.json`. No boards: they are
  derived from the archive's design files.
- `quick/`: the quick tier before and after, and the comparison.
- `grids/`: full-mode placement grids (RF weight × decap hold × seed; held-tie standoff), measured with `score.py` (RF pad-span
  HPWL; decap distance to the nearest U* pad on the cap's net, an approximation of the archive's measure).
