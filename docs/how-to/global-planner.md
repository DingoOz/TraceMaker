---
status: current
code: [src/route/global_router.hpp, src/route/global_router.cpp, src/route/router.cpp, src/app/main.cpp, src/app/route_job.cpp]
reviewed: 2026-12-14
---

# Use the global planner

TraceMaker includes an opt-in 3-D tile-graph global planner
([`src/route/global_router.cpp`](../../src/route/global_router.cpp)). By default the router runs detailed octilinear A\*
directly (`--router-mode=astar`), because measured benchmarks show the coarse tile planner either loses completion or
is neutral on real PCB sets. Use `--router-mode` to select it for experiments, telemetry, or side-by-side benchmarks.

## How the global planner works

1. **Coarse 3-D tile graph.** The board bounding box is divided into square tiles of `8 × pitch` (clamped to
   `1.5–5.0 mm`), one grid per copper layer.
2. **Cut-sampled capacities.** Each tile boundary is tested across eight cut lines between adjacent tile centres with
   the exact fixed-obstacle model (`Obstacles::fixed_code`), taking the minimum number of tracks that fit across the
   narrowest cut. Each tile also counts free via sites on a grid of via pitches.
3. **Net-shared PathFinder negotiation.** Every two-pin connection is routed on the tile graph with A\* using integer
   costs (length + via cost + congestion + history). Connections of the same net share tile edges without paying
   congestion to themselves, forming shared trunks, and overflowed edges/via tiles are ripped up and re-routed for up
   to eight negotiation rounds.
4. **R6 cut proofs.** When global planning or `--cut-report` runs, every cut line across the whole board checks total
   track capacity against nets whose end pads lie on opposite sides without a bridging pad (`CutLine`).

## Select a routing mode

```bash
# Default: detailed octilinear A* with GPU/CPU cost-to-go field heuristic
build/release/src/app/tracemaker route board.kicad_pcb -o out.kicad_pcb --router-mode=astar

# Coarse corridors: guide detailed A* inside per-connection tile corridors (soft penalty)
build/release/src/app/tracemaker route board.kicad_pcb -o out.kicad_pcb --router-mode=global

# Confined corridors: restrict each connection's first search window to its corridor
build/release/src/app/tracemaker route board.kicad_pcb -o out.kicad_pcb --router-mode=global-confine

# Congestion map: keep unconfined windows, penalise steps through tiles filled >= 6/8
build/release/src/app/tracemaker route board.kicad_pcb -o out.kicad_pcb --router-mode=global-congestion
```

Legacy and tuning flags remain available:

| Option | Effect |
|---|---|
| `--global` | Equivalent to `--router-mode=global` |
| `--global-confine` | With `--global`, blocks cells outside the connection's corridor on its first search |
| `--global-corridor-only` | With `--global-confine`, skips wide strict windows on corridor failure and goes straight to negotiation |
| `--global-congestion` | Equivalent to `--router-mode=global-congestion` |
| `--global-congestion-from N` | Congestion threshold in eighths of tile capacity (default `6`) |
| `--global-congestion-pen F` | Extra cost in pitches per lattice step per eighth above the threshold (default `0.5`) |
| `--cut-report` | Runs the global capacity/cut analysis and reports `/cuts` without altering detailed routing |

Passing `--router-mode=astar` together with `--global` or `--global-congestion` is rejected as conflicting.

## Telemetry and diagnostics

When any global mode or `--cut-report` runs, the route log prints a summary line:

```text
  global plan: 16 x 12 x 2 tiles (2.80 mm), 0 overflow edges, 0 overflow via tiles (setup 0.042 s, route 0.005 s)
```

With `--json summary.json`, `summary["global_plan"]` records:

| Field | Meaning |
|---|---|
| `mode` | Selected mode (`global`, `global-confine`, `global-corridor-only`, `global-congestion`, `global+congestion`, or `cut-report`) |
| `tiles_x`, `tiles_y`, `layers` | Dimensions of the 3-D tile grid |
| `tile_mm` | Tile size in millimetres |
| `overflow_edges`, `total_overflow` | Tile edges still over capacity after negotiation and total excess demand |
| `overflow_via_tiles` | Tiles whose planned via demand exceeds free via sites |
| `seconds_capacity`, `seconds_route` | Obstacle-sampling setup time and tile-graph negotiation time |
| `util_eighths` | Histogram of tile utilisation in eighths of capacity (`lt4`, `4_5`, `6_7`, `8_11`, `ge12`) |

Default `astar` runs do not run the tile graph and omit `global_plan`.

## Why it stays off by default

Across three benchmark rounds on 18 hard boards at 100 M expansions ([doc 05 §13, §16, §19](../05-routing.md#19-global-router-v2-and-the-close-of-m6-2026-10-06),
[D53](../decisions/D053.md), [D56](../decisions/D056.md)), tile-graph routing was fast (`0.02–0.5 s` routing plus
`0.4–1.3 s` setup) — which is why no GPU port was built for it — but corridors cost completion (`12,967` vs. `13,305`
baseline, `12,735` confined) and the congestion map was within noise (`13,324` vs. `13,305`).

On the `quick` tier (30 PCBench tier-A boards, `--work 1000000 --variants 1 --no-gpu`):

| Mode | Clean pass | Mean completion | Route CPU time |
|---|--:|--:|--:|
| `astar` (default) | 53.3% (16/30) | 93.9% | 55 s |
| `global` | 46.7% (14/30) | 91.0% | 68 s |
| `global-congestion` | 53.3% (16/30) | 93.9% | 66 s |

Most routing failures on real PCBs are local pin-access bottlenecks (boxed-in SMD/BGA pins) that `1.5–5.0 mm` tiles
cannot see, rather than tile-scale channel overflow.

## Benchmark modes side by side

Use [`bench/run.py`](../../bench/run.py) and [`bench/compare_runs.py`](../../bench/compare_runs.py) to compare modes
at an equal deterministic work budget:

```bash
python3 bench/run.py --set quick --work 1000000 --route-args "--variants 1 --no-gpu --router-mode=astar" --jobs 4 --name cmp-astar
python3 bench/run.py --set quick --work 1000000 --route-args "--variants 1 --no-gpu --router-mode=global" --jobs 4 --name cmp-global
python3 bench/run.py --set quick --work 1000000 --route-args "--variants 1 --no-gpu --router-mode=global-congestion" --jobs 4 --name cmp-cong
python3 bench/compare_runs.py cmp-astar cmp-global
python3 bench/compare_runs.py cmp-astar cmp-cong
```
